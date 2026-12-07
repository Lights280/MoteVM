# moteir LLVM-IR 翻译器

[简体中文](moteir.md) | [English](../en/self/moteir.md)

`moteir` 把文本 LLVM-IR（`.ll`）翻译成 Mote Assembly（`.mta`），再由现有 [moteasm](moteasm.md)
汇编为 MOTEBC 1.0。它**不链接 LLVM**：解析器与降级器都是仓库内的 C++20 代码，零第三方依赖。
工具链总览见 [05 · 工具链](../05-toolchain.md)，ISA 见 [01 · ISA 参考](../01-isa.md)。

```text
foo.c --clang--> foo.ll --moteir--> foo.mta --moteasm--> foo.mbc --motevm--> stdout/trap
```

## 1. 输入约定

v1 面向 **32 位指针**、`-O0` 的 clang 输出：

```bash
clang --target=i386-unknown-none -S -emit-llvm -O0 -fno-builtin foo.c -o foo.ll
```

- `target datalayout` 中默认指针必须为 32 位（`p:32:32` 或 `p:32`）；`p:64:64` 报 `E050`。
  没有 datalayout 时按 32 位处理。
- 支持 opaque `ptr`；旧的 `i8*`、`i32*` 形式也可解析。
- 解析器跳过注释、`source_filename`、`target triple`、`attributes #N`、元数据 `!N`、comdat、
  链接/可见性修饰、参数属性（`noundef`、`align`、`nonnull` 等）和指令标志（`nsw`、`inbounds` 等）。
- `-O1`/`-O2` 可能把循环数学拓宽到 `i33`/`i64`；v1 会明确拒绝（`E051`）。请从 `-O0` 开始。

## 2. 支持范围

### 2.1 类型

| IR 类型 | 处理 |
|---|---|
| `void` | 支持（返回值忽略） |
| `i1`、`i8`、`i16`、`i32` | 支持 |
| `float` | 支持（IEEE-754 binary32） |
| `ptr`（opaque 或 `T*`） | 支持，32 位字节地址 |
| `[N x T]`、`{T,...}` | 仅用于 `alloca`、GEP 与全局布局 |
| `i64`、`i33`、`double`、`half`、向量、打包结构 | 拒绝 `E051`/`E056` |
| 按值传递/返回的聚合 | 拒绝 `E051` |

### 2.2 全局与函数

- 全局标量/数组/字符串/结构常量作为 `.string` 常量发射；运行时通过内置宿主函数
  `const_addr` 取地址。MoteVM 的常量内存当前可写，因此可写全局也放在常量池。
- `define`/`declare`；参数与返回值个数 ≤16；外部可见的 `define` 带 `flags=0x01`。
- `declare` 的宿主函数调用降级为 `.import` + `hostcall`；同名不同 arity 报 `E057`。
- 拒绝：varargs、>16 参数、聚合参数/返回、间接调用、`invoke`/异常、原子操作、
  `indirectbr`、内联汇编、非零地址空间、thread-local。

### 2.3 指令

| 类别 | 支持 |
|---|---|
| 终结 | `ret`、`br`、`switch`、`unreachable` |
| 整数 | `add/sub/mul/sdiv/udiv/srem/urem`、`and/or/xor`、`shl/lshr/ashr` |
| 浮点 | `fadd/fsub/fmul/fdiv/fneg`、`fcmp` 全部谓词 |
| 比较 | `icmp` 全部谓词 |
| 转换 | `trunc/zext/sext/bitcast/ptrtoint/inttoptr/sitofp/fptosi`（`uitofp`/`fptoui` 拒绝） |
| SSA | `phi`、`select`、`freeze`（按 `mov`） |
| 内存 | `alloca`、`load`、`store`、`getelementptr` |
| 调用 | 直接 `call`（已定义函数或 `declare` 的宿主函数） |
| 常量表达式 | `getelementptr`、`ptrtoint`、`inttoptr`、`bitcast` |

内建函数：`llvm.memcpy`/`llvm.memset`/`llvm.memmove` 降级为模块内生成的字节循环辅助函数；
`llvm.fmuladd`/`llvm.fma`（f32）、`llvm.fabs.f32`、`llvm.sqrt.f32`、`llvm.smax/smin/umax/umin`
内联降级；`llvm.dbg.*`、`llvm.lifetime.*`、`llvm.assume`、`llvm.invariant.*` 等无副作用内建被忽略；
`llvm.trap` → `TRAP InternalError`，`llvm.debugtrap` → `BREAKPOINT`。其余 `llvm.*` 报 `E051`。

## 3. 降级约定

- **寄存器**：`r0..r15` 传参（调用之间可作临时寄存器），`r13..r17` 为降级临时寄存器，
  SSA 值使用 `r18..r255`。每个函数最多 238 个 SSA 值；超过报 `E054`（不实现溢出到内存）。
- **常量**：无“加载立即数”指令，使用 `ZERO` + `LLO` + `LHI` 构造 32 位值。
- **窄整数**：寄存器内统一零扩展；有符号 `sdiv/srem/ashr` 与有符号比较按需符号扩展；
  算术结果按宽度掩码；移位计数按宽度掩码。
- **内存**：地址总是先算进寄存器，再 `LOAD/STO rD, rAddr, 0`。`i8/i16/i1` 用 4 字节读改写，
  相邻字节保持不变。
- **GEP**：按结构体字段偏移与数组元素大小计算字节偏移；动态下标用 `MUL` + `ADD` 折叠到基址。
- **`alloca`**：降级为 `mem_alloc`（8 字节对齐、不回收）。动态数量先乘元素大小。
- **调用**：实参放入 `r0..r(n-1)`；`CALL` 只把返回值写回调用者目标寄存器，其余寄存器修改被丢弃，
  因此 `r18..r255` 的 SSA 值跨调用保持。
- **控制流**：`phi` 在每条前驱边上用跳板复制实现；`select` 与 `switch` 降为比较 + 分支。
- **入口**：默认 `main`；若入口 arity 非 0，生成 arity 0 的 `__mote_entry` 包装函数。
- **浮点**：仅 binary32；`fcmp` 的 ordered/unordered 谓词用 `FEQ/FNE/FLT/FLE/FGT/FGE` 组合实现。

## 4. 命令行

```text
moteir [options] <input.ll>

options:
  -o, --output FILE       output .mta (default: input with .mta; '-' = stdout)
      --entry NAME        entry function (default: main)
      --module-name NAME  META module name (default: input file stem)
      --version | --help
```

- 输入可用 `-` 表示 stdin；此时必须显式给 `-o`。
- 默认输出路径为输入扩展名替换成 `.mta`；`-o -` 写 stdout。
- 输入与输出不能是同一路径。
- 写文件前会把生成的文本交给 `ASM::assemble` 自检；自检失败按内部错误处理（`E058`，退出 4），
  分支超范围（汇编器 `E012`）映射为 `E055`（退出 2）。

退出码：`0` 成功，`1` 用法，`2` 输入/翻译错误，`4` 内部或 I/O 错误。

## 5. 诊断码

| 码 | 含义 | 退出 |
|---|---|---|
| `E050` | `.ll` 词法/语法错误，或 datalayout 不是 32 位指针 | 2 |
| `E051` | 不支持的类型/指令/内建/构造 | 2 |
| `E052` | 入口缺失、只有声明或非法 | 2 |
| `E053` | 函数/参数/表限制或重复定义 | 2 |
| `E054` | 函数需要超过 238 个 SSA 寄存器 | 2 |
| `E055` | 分支超出 JZ/JNZ 的 ±32 KiB 范围 | 2 |
| `E056` | 全局/布局错误（指针初值、打包/零大小类型等） | 2 |
| `E057` | import 冲突或非法 import 名称 | 2 |
| `E058` | 生成的 `.mta` 未通过汇编器自检 | 4 |
| `E059` | 内部不变量失败 | 4 |

## 6. 限制

- 不读 bitcode，不直接输出 `.mbc`，不引入 LLVM 依赖。
- 不支持 `i64`/`f64`、向量、按值聚合、间接调用/跳转、异常、原子、varargs、调试 `.loc`。
- 全局中的非空指针初值没有重定位支持，v1 直接拒绝（`E056`）。
- `alloca` 使用 `mem_alloc`，内存不回收；循环中的 `alloca` 会持续增长。
- `JZ/JNZ` 范围仅 ±32 KiB；超长函数直接报 `E055`，不做分支岛。
- 无寄存器溢出：单函数 >238 个 SSA 值直接报 `E054`。
- 可写全局依赖“常量池内存可写”这一当前 VM 行为。
- `const_addr` 与 `mem_alloc` 是 CLI/嵌入方注册的宿主函数；嵌入方必须自行注册。
- `i8/i16` 读改写会触及目标字节所在的 4 字节字；在 64 KiB 块或内存末尾附近可能触发
  `MEMORY_FAULT`（`mem_alloc` 返回 8 字节对齐，堆上分配通常安全）。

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
