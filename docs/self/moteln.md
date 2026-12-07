# moteln 静态链接器

[简体中文](moteln.md) | [English](../en/self/moteln.md)

`moteln` 把多个 MOTEBC 1.0 模块（`.mbc`）合并成一个模块。它只做**链接期**工作：
输出里的跨模块调用已经是普通 `CALL`，`motevm` 不需要任何改动，产物仍是标准 MOTEBC 1.0。
工具链总览见 [05 · 工具链](../05-toolchain.md)，模块格式见 [02 · 字节码格式](../02-bytecode-format.md)。

```text
app.mbc + lib.mbc --moteln--> linked.mbc --motevm--> stdout/trap
```

边界：

- 不做运行时动态加载/卸载，也不生成可重定位对象。
- 不接受 `.mtr` 归档作为输入；需要先解包出 `.mbc`。
- 扁平命名空间，只有精确 `(name, arity)` 匹配；没有命名空间或函数级去重。

## 1. 用法

```text
moteln [options] <input.mbc>...
```

输入按命令行顺序合并；第一个输入同时提供默认入口和默认 META。

```bash
moteln app.mbc lib.mbc -o linked.mbc
motevm linked.mbc
```

## 2. 符号解析

- **导出**：FUNCS 表项的 bit0（汇编语法 `.func name <arity> <regs> flags=1`）。匿名导出函数无法被引用。
- **调用方**：用普通 `.import name <arity>` 声明依赖，并用 `hostcall` 调用，参数在 `r0..r(arity-1)`，返回值写目标寄存器。
- 若**另一个输入**导出了同名、同 arity 的函数，`moteln` 把该 `HOSTCALL` 重写成指向合并后 FUNCS 索引的 `CALL`，并从 IMPORTS 表移除该 import。
- 没有匹配的 import（包括 `print`、`const_addr` 等宿主函数）原样保留，由 `motevm` 在加载期绑定。
- `--host NAME` 强制指定名字继续作为宿主 import，解决与导出同名的歧义。
- 模块 import 自己导出的同名函数**不会**解析为自身（那会形成递归）；它仍按宿主 import 处理。需要调用自身函数时直接写 `CALL`/`call`。
- 重复导出名、同名不同 arity、跨输入同名 import 不同 arity 都是错误。
- 非导出函数/全局跨输入重名时，保留第一个名字，后续重名项在 FUNCS/GLOBALS 中匿名化（仅影响调试元数据）。

`CALL` 与 `HOSTCALL` 的寄存器约定兼容：实参都在 `r0..r(arity-1)`，返回值都写目标寄存器；
被调函数对其余寄存器的修改不会回传给调用者。

## 3. 常量与 `const_addr` / `const_len`

CONST 表按输入顺序合并，并按 `(kind, payload)` 精确去重。合并后，除首个输入外，所有模块的
**常量索引都会移位**；首个输入若有重复常量也可能移位。

`const_addr` / `const_len` 接收的是运行时数字索引，链接器无法可靠改写。因此：

- 当某个 import 了 `const_addr` / `const_len` 的模块其常量索引确实会移位时，默认报 `E043` 并拒绝链接。
- 首个输入的常量索引通常保持不变（合并从空表开始、按输入顺序追加），因此首个输入导入 `const_addr` 是安全的；后续输入若完全被前面的常量去重吸收，也可能保持恒等。实现会逐模块检查索引映射，只拒绝真正移位的模块。
- `--allow-const-shift` 显式承担该风险后才继续；此时这些脚本的常量寻址可能失效。
- 守卫基于 import 名称；手写字节码直接硬编码常量索引而不 import `const_addr`/`const_len` 时无法检测。

## 4. 入口与元数据

- 默认入口：第一个输入的 `header.entry`。
- `--entry NAME`：在合并后的函数中按名字选择唯一函数，且 arity 必须为 0。
- `--module-name NAME`：覆盖输出 META 的模块名；缺省沿用第一个输入。
- 其余 META（源文件名、build id、comment）继承第一个输入。
- DEBUG 段默认保留；`.loc` / `.local` 的 pc 是函数内相对值，合并时原样复制，局部变量名常量索引会重映射。`--no-debug` 丢弃调试段。
- 注意：DEBUG 行号表不存储每个函数的文件名。链接后 `.loc` 的文件名统一取自第一个输入的 META key 2，因此跨模块调试时行号保留，但文件名可能指向第一个输入。

## 5. 选项

| 选项 | 说明 |
|---|---|
| `-o, --output FILE` | 输出 `.mbc`，必填；`-` = stdout |
| `--entry NAME` | 入口函数名（默认第一个输入的入口） |
| `--module-name NAME` | 输出 META 模块名 |
| `--no-debug` | 不生成 DEBUG 段 |
| `--host NAME` | 该名字保持为宿主 import，可重复 |
| `--allow-const-shift` | 允许 `const_addr`/`const_len` 索引移位 |
| `--version` / `--help` | 版本 / 帮助 |

退出码：`0` 成功，`1` 用法，`2` 输入或链接错误，`4` 内部或 I/O 错误。

## 6. 诊断码

| 码 | 含义 |
|---|---|
| `E040` | 输入无法读取、加载或通过 `Parse`/验证器 |
| `E041` | 跨输入重复导出名 |
| `E042` | import 与导出 arity 冲突，或同名 import 跨输入 arity 冲突 |
| `E043` | 检测到 `const_addr`/`const_len`，未给 `--allow-const-shift` |
| `E044` | 入口缺失、歧义或 arity 非 0 |
| `E045` | 合并后的表或 16 位索引超限 |
| `E046` | 输出镜像未通过自检 |
| `E047` | 内部不变量失败 |

## 7. 示例

`lib.mta`：

```mta
.module "lib"
.entry bmain
.func add 2 2 flags=1
    add r0, r0, r1
    ret r0
.end
.func bmain 0 1
    ret r0
.end
```

`app.mta`：

```mta
.module "app"
.import add 2
.import print 1
.entry main
.func main 0 4
    llo r0, 2
    llo r1, 3
    hostcall r2, add
    mov r0, r2
    hostcall r3, print
    ret r0
.end
```

```bash
moteasm lib.mta -o lib.mbc
moteasm app.mta -o app.mbc
moteln app.mbc lib.mbc -o linked.mbc
motevm linked.mbc       # 输出 5
motedis linked.mbc      # 可见 CALL r2, add，IMPORTS 只剩 print
```

## 8. 限制

- 所有输入必须在链接期已知；没有运行时加载、卸载或模块隔离。
- 每个输入 ≤ 64 MiB，CLI 读取的输入总量 ≤ 256 MiB。
- 合并后每张表 ≤ 65536 项，`CALL` 索引为 16 位，输出 ≤ 64 MiB。
- 不处理 `.mtr`；不保留各输入独立的常量索引空间。
