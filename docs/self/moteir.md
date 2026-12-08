# moteir LLVM-IR 翻译器

[简体中文](moteir.md) | [English](../en/self/moteir.md)

`moteir` 把文本 LLVM-IR（`.ll`）翻译成 Mote Assembly（`.mta`），再由现有 [moteasm](moteasm.md)
汇编为 MOTEBC 1.0。它**不链接 LLVM**：解析器与降级器都是仓库内的 C++20 代码，零第三方依赖。
工具链总览见 [05 · 工具链](../05-toolchain.md)，ISA 见 [01 · ISA 参考](../01-isa.md)。

```text
foo.c --clang--> foo.ll --moteir--> foo.mta --moteasm--> foo.mbc --motevm--> stdout/trap
```

## 1. 输入约定

支持 **32 位或 64 位指针**、`-O0` 的 clang 输出：

```bash
clang --target=i386-unknown-none -S -emit-llvm -O0 -fno-builtin foo.c -o foo.ll
clang --target=x86_64-unknown-none -S -emit-llvm -O0 -fno-builtin foo64.c -o foo64.ll
```

- `target datalayout` 中默认指针必须为 32 位（`p:32:32`/`p:32`）或 64 位（`p:64:64`/`p:64`）；
  其他宽度报 `E050`。同时解析 `i64:`/`f64:` 对齐；多个冲突的 datalayout 报 `E050`。
  没有 datalayout 时按 32 位处理。
- VM 地址空间仍是 4 GiB：`p:64:64` 的指针用 64 位值对表示，解引用前检查高 32 位为零。
- 支持 opaque `ptr`；旧的 `i8*`、`i32*` 形式也可解析。
- 解析器跳过注释、`source_filename`、`target triple`、`attributes #N`、元数据 `!N`、comdat、
  链接/可见性修饰、参数属性（`noundef`、`align`、`nonnull` 等）和指令标志（`nsw`、`inbounds` 等）。
- `-O1`/`-O2` 可能把循环数学拓宽到 `i33` 等非标准宽度；这些仍明确拒绝（`E051`）。
  支持 i64，但不支持 i33。请从 `-O0` 开始。

## 2. 支持范围

### 2.1 类型

| IR 类型 | 处理 |
|---|---|
| `void` | 支持（返回值忽略） |
| `i1`、`i8`、`i16`、`i32`、`i64` | 支持；i64 用两个 32 位槽 `(lo, hi)` |
| `float` | 支持（IEEE-754 binary32） |
| `double` | 支持（IEEE-754 binary64，两个槽；运行时走宿主 helper） |
| `ptr`（opaque 或 `T*`） | 支持，按 datalayout 为 32 位或 64 位字节地址 |
| `[N x T]`、`{T,...}` | 仅用于 `alloca`、GEP 与全局布局 |
| `i33`、`half`/`bfloat`/`fp128`、向量、打包结构 | 拒绝 `E051`/`E056` |
| 按值传递/返回的聚合 | 拒绝 `E051` |

### 2.2 全局与函数

- 只读全局作为 `.string` 常量发射；运行时通过内置宿主函数 `const_addr` 取地址。
  可写全局默认仍放常量池（`--writable-globals=const`，依赖常量内存可写，发 `W051`）；
  `--writable-globals=runtime` 时改为 `mem_alloc` + 只读模板复制。
- `define`/`declare`；参数与隐藏参数合计 **≤16 个 32 位槽**；外部可见的 `define` 带 `flags=0x01`。
- 返回 i64/f64 的内部函数使用隐藏 sret 指针（每帧 `mem_alloc(8)`）；入口函数不得返回 64 位值。
- `declare` 的宿主函数调用降级为 `.import` + `hostcall`；同名不同 arity 报 `E057`。
  返回 i64/f64 的宿主声明额外要求 `name_hi` 伴生导入（低/高 32 位两次调用）。
- 拒绝：varargs、>16 参数、聚合参数/返回、间接调用、`invoke`/异常、原子操作、
  `indirectbr`、内联汇编、非零地址空间、thread-local。

### 2.3 指令

| 类别 | 支持 |
|---|---|
| 终结 | `ret`、`br`、`switch`、`unreachable` |
| 整数 | `add/sub/mul/sdiv/udiv/srem/urem`、`and/or/xor`、`shl/lshr/ashr` |
| 浮点 | `fadd/fsub/fmul/fdiv/fneg`、`fcmp` 全部谓词 |
| 比较 | `icmp` 全部谓词 |
| 转换 | `trunc/zext/sext/bitcast/ptrtoint/inttoptr/sitofp/uitofp/fptosi/fptoui/fpext/fptrunc` |
| SSA | `phi`、`select`、`freeze`（按 `mov`） |
| 内存 | `alloca`、`load`、`store`、`getelementptr` |
| 调用 | 直接 `call`（已定义函数或 `declare` 的宿主函数） |
| 常量表达式 | `getelementptr`、`ptrtoint`、`inttoptr`、`bitcast` |

内建函数：`llvm.memcpy`/`llvm.memset`/`llvm.memmove` 降级为模块内生成的字节循环辅助函数；
`llvm.fmuladd`/`llvm.fma`（f32）、`llvm.fabs.f32`、`llvm.sqrt.f32`、`llvm.smax/smin/umax/umin`
内联降级；`llvm.dbg.*`、`llvm.lifetime.*`、`llvm.assume`、`llvm.invariant.*` 等无副作用内建被忽略；
`llvm.trap` → `TRAP InternalError`，`llvm.debugtrap` → `BREAKPOINT`。其余 `llvm.*` 报 `E051`。

## 3. 降级约定

- **寄存器/槽**：`r0..r15` 传参，`r13..r17` 为降级临时寄存器，SSA 值使用 `r18..r255`。
  每个函数最多 **238 个物理 32 位槽**；i64/f64/p64 占 2 个连续槽（`(lo, hi)`），其余占 1 槽。
  超过报 `E054`（不实现溢出到内存）。`.func arity` 是槽数（含隐藏参数），上限 16。
- **常量**：无“加载立即数”指令，使用 `ZERO` + `LLO` + `LHI` 构造 32 位值；64 位常量拆成两半。
- **窄整数**：寄存器内统一零扩展；有符号 `sdiv/srem/ashr` 与有符号比较按需符号扩展；
  算术结果按宽度掩码；移位计数按宽度掩码。
- **i64**：add/sub/neg/bitwise/icmp 内联；mul/div/rem/shift 走宿主 helper。
  有符号除零与 `INT64_MIN/-1` 在调用前显式 `TRAP`。
- **f64**：算术、比较与转换走宿主 helper；`fneg`/`fabs` 内联翻转符号位。
  f64→int 越界或 NaN 在调用前检查并 `TRAP NumericConversion`。
- **内存**：地址先算进寄存器，再 `LOAD/STO rD, rAddr, 0`。64 位对象拆成两次 4 字节访问，
  访问前检查 `addr <= 0xFFFFFFF8`。`i8/i16/i1` 使用对齐字读改写（`addr & ~3`）；
  i16 在 `addr&3==3` 时拆成两次单字节 RMW。
- **p64**：64 位值对；指针算术按 64 位进行；解引用前要求高 32 位为零，否则 `TRAP NullAccess`。
  `const_addr`/`mem_alloc` 的 32 位地址零扩展为 `(addr, 0)`。
- **GEP**：按结构体字段偏移与数组元素大小计算字节偏移；p32 用低 32 位，p64 用 64 位加法；
  动态下标按源宽度符号扩展到指针宽度。
- **`alloca`**：降级为 `mem_alloc`（8 字节对齐、不回收）。动态数量先乘元素大小；
  64 位 count 明确拒绝。
- **调用**：实参按槽放入 `r0..r(n-1)`；隐藏 globals base、隐藏 sret 依次排在用户参数之后。
- **控制流**：`phi` 在每条前驱边上用跳板复制实现（支持成对寄存器）；`select` 与 `switch`
  降为比较 + 分支；2 槽 `switch` 明确拒绝。
- **入口**：默认 `main`；若入口 arity 非 0 或需要 runtime 全局初始化，生成 arity 0 的
  `__mote_entry` 包装函数。入口不得返回 64 位值。
- **可写全局**：默认 `const`（依赖常量池可写，发 `W051`）；`runtime` 模式把可写全局放入
  只读模板，入口包装用 `mem_alloc` + `__mote_memcpy` 初始化，受影响函数通过隐藏 base 参数访问。
- **浮点**：f32 用 VM 的 binary32 指令；f64 使用宿主 `double` helper（`_lo`/`_hi` 两次调用）。

## 4. 命令行

```text
moteir [options] <input.ll>

options:
  -o, --output FILE       output .mta (default: input with .mta; '-' = stdout)
      --entry NAME        entry function (default: main)
      --module-name NAME  META module name (default: input file stem)
      --writable-globals=const|runtime
                          writable global storage (default: const)
      --host-manifest FILE
                          write required host imports as name<TAB>arity
      --version | --help
```

- 输入可用 `-` 表示 stdin；此时必须显式给 `-o`。
- 默认输出路径为输入扩展名替换成 `.mta`；`-o -` 写 stdout。
- 输入、输出与 manifest 不能互相是同一路径。
- 写文件前会把生成的文本交给 `ASM::assemble` 自检；自检失败按内部错误处理（`E058`，退出 4），
  `JZ/JNZ` 超范围报 `E055`、`JMP` 超范围报 `E060`（退出 2）。
- `--host-manifest` 列出实际使用的全部 import（含 `const_addr`/`mem_alloc` 与 `_hi` 伴生）。

退出码：`0` 成功，`1` 用法，`2` 输入/翻译错误，`4` 内部或 I/O 错误。

## 5. 诊断码

| 码 | 含义 | 退出 |
|---|---|---|
| `E050` | `.ll` 词法/语法错误，或 datalayout 非法/冲突 | 2 |
| `E051` | 不支持的类型/指令/内建/构造 | 2 |
| `E052` | 入口缺失、只有声明、返回 64 位值或非法 | 2 |
| `E053` | 函数/参数/表限制或重复定义 | 2 |
| `E054` | 函数需要超过 238 个物理槽 | 2 |
| `E055` | 分支超出 JZ/JNZ 的 ±32 KiB 范围 | 2 |
| `E056` | 全局/布局错误（指针初值、打包/零大小类型等） | 2 |
| `E057` | import 冲突、非法名称或 `_hi` 伴生冲突 | 2 |
| `E058` | 生成的 `.mta` 未通过汇编器自检 | 4 |
| `E059` | 内部不变量失败 | 4 |
| `E060` | `JMP` 超出 int24 范围 | 2 |
| `E061` | 槽 arity 超 16（含隐藏参数） | 2 |
| `E062` | 内部 64 位值/对不匹配 | 4 |

警告：`W051` 可写全局依赖常量池可写（`--writable-globals=const`）。

## 6. 限制

- 不读 bitcode，不直接输出 `.mbc`，不引入 LLVM 依赖。
- 支持 `i64`/`f64`/`p64`；仍不支持 `i33`、`half`/`bfloat`/`fp128`、向量、按值聚合、
  间接调用/跳转、异常、原子、varargs、调试 `.loc`。
- `p64` 是 64 位值对，VM 地址空间仍是 4 GiB；高 32 位非零的解引用直接 trap。
- 全局中的非空指针初值没有重定位支持，直接拒绝（`E056`）。
- `alloca` 与 sret 缓冲使用 `mem_alloc`，内存不回收；循环中的 `alloca` 会持续增长，
  每次调用返回 64 位值的函数会为 sret 缓冲分配 8 字节。
- `JZ/JNZ` 范围仅 ±32 KiB、`JMP` 仅 ±8 MiB；超限报 `E055`/`E060`，不做分支岛。
- 无寄存器溢出：单函数 >238 个物理槽直接报 `E054`。
- 默认 `--writable-globals=const` 依赖“常量池内存可写”；`runtime` 模式不依赖该行为，
  但首版只保证单模块程序（`moteln` 跨模块的隐藏 base 协商未实现）。
- `const_addr`、`mem_alloc` 以及 i64/f64 helper 是 CLI/嵌入方注册的宿主函数；
  嵌入方必须自行注册（`--host-manifest` 可列出清单）。
- i8/i16 使用对齐字 RMW，不会跨 64 KiB 块；i16 在字末拆成两次单字节 RMW。

## 7. 示例

`add.c`：

```c
void print(int);
int add(int a, int b) { return a + b; }
int main(void) { print(add(2, 3)); return 0; }
```

```bash
clang --target=i386-unknown-none -S -emit-llvm -O0 -fno-builtin add.c -o add.ll
moteir add.ll -o add.mta
moteasm add.mta -o add.mbc
motevm add.mbc          # 输出 5
```
