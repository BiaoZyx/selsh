# Selsh TODO

> 愿景：一个兼容 POSIX sh、逐步对齐 bash，并带有现代交互体验（补全、autosuggestions、高亮、行编辑）的 shell。
> 原则：每对齐一个功能，就同时对齐它对应的选项与测试。

## 最近完成（本次会话）

- [x] arena `stcheckpoint` / `strewind` 接入 REPL，每条命令后回收；作者新版分配器为非破坏式 rewind + block 复用
- [x] lexer 性能：words 79.8 → 35.4 ns/token，mixed 68.0 → 28.1 ns/token，operators ≈10 ns/token（CPU 固定、5 轮中位数）
- [x] 75 例差分语料，busybox ash / dash / yash 全部一致
- [x] 数组核心（稀疏、负索引、`${a[@]}`、`${!a[@]}`、`a+=(...)`、`read -a`、`declare -a/-A`）
- [x] `local` / `declare` / `typeset` 函数帧与动态作用域
- [x] `[[ ... ]]`、`(( ))`、`for ((...))`、大括号展开、`$'...'`、模式替换
- [x] 进程替换 `<(...)` / `>(...)`
- [x] `read -n -N -d -t -u -p -s -a`
- [x] `shopt` 框架与 `nullglob`、`failglob`、`dotglob`
- [x] 多行提示符重绘、`PROMPT_COMMAND`、`$-` 含 `i`、提示符八进制转义
- [x] 补全隐藏文件、`~` 路径、`+=` 赋值、数组下标算术、`[[ ]]` 逐字符模式
- [x] `history`、`pushd/popd/dirs`、`bind -x`
- [x] vim 模式：模式指示、`o`/`O`、操作符、计数、yank/paste、undo、visual
- [x] `mapfile`/`readarray`、`printf -v`

## 优先级总览（从高到低）

### P0：先补齐原定于 bash 之前的 POSIX 项

- [ ] P0-1 验收：扩充 `tests/` 到 150+ POSIX 用例、逐节 POSIX checklist、错误路径测试、ASan/UBSan 或 valgrind
- [ ] P0-2 展开语义：`$@`/`$*` 完整组合、未设置 vs 空值、IFS 组合、展开顺序、glob 与引号逐字符
- [ ] P0-3 `set -e` / `set -u` 的逐条上下文规则
- [ ] P0-4 保留字上下文识别、语法错误信息与恢复位置
- [ ] P0-5 heredoc 续行/`<<-` 完整规则、`$0` 规则、算术赋值副作用
- [ ] P0-6 管道子 shell 语义与 `lastpipe`
- [ ] P0-7 架构清理：错误处理约定、内存所有权、parser/executor/expansion 内部接口

### P1：bash 核心对齐

- [x] P1-1a 数组基础、`${x/pat/rep}`、`${x:off:len}`、`${!x}`、`${!a[@]}`
- [ ] P1-1b `${x@Q}`、`${x^^}`、`${!prefix*}`、切片/关联数组完整语义
- [ ] P1-2 `extglob`、`globstar`、`nocaseglob`、`lastpipe`
- [x] P1-3 进程替换 `<(...)` / `>(...)`
- [x] P1-4a `printf -v`、`mapfile`/`readarray`
- [ ] P1-4b `select`、`coproc`、`time`
- [x] P1-5a `pushd/popd/dirs`、`history`
- [ ] P1-5b `disown`、`complete`/`compgen`
- [x] P1-6a `shopt` 框架、`-s/-u/-q/-p/-o`、`nullglob/failglob/dotglob`
- [ ] P1-6b 全量选项行为与冲突规则
- [x] P1-7a `$RANDOM`、`$SECONDS`、`$PIPESTATUS`
- [ ] P1-7b `$LINENO`、`$BASH_SOURCE`

### P2：现代化交互打磨

- [ ] P2-1 补全：候选菜单、模糊匹配、大小写不敏感
- [ ] P2-2 autosuggestions：基于补全、模糊匹配
- [ ] P2-3 高亮主题与颜色配置
- [ ] P2-4 历史：Ctrl-R 反向搜索、多会话共享
- [ ] P2-5 自定义键绑定、提示符颜色/退出码/git 状态
- [ ] P2-6 `setopt` 值型选项、近似建议、`.selshrc` 持久化
- [ ] P2-7 vim 模式完整键位与 text objects
- [ ] P2-8 `src/Selshline` 接口抽取并并入 REPL

## 0. 当前状态

- [x] `make` 生成 `build/selsh`
- [x] 目录：`include/`、`libs/`、`scripts/`、`utils/`、`src/`、`src/Selshline/`
- [x] 基础执行器：外部命令、管道、重定向、逻辑连接、循环、条件、case、函数
- [x] heredoc、globbing、字段分割、常用参数展开、反引号命令替换
- [x] 常用内建：`read printf . exec wait command type umask kill set eval trap`
- [x] 小型差分语料：busybox ash 33/33、dash 33/33、yash 33/33、bash 34/34
- [x] Oil spec 测试接入：posix.test.sh 15/15
- [x] bash 扩展：`[[ ]]`、数组基础、`local/declare`、大括号展开、`$'...'`、`(( ))`、`for ((...))`、`${x/pat/rep}`、`${x:off:len}`
- [ ] 完整 POSIX 一致性（见第 2 节）
- [ ] bash 对齐（见第 3 节）
- [ ] 现代化交互（见第 4 节）

> 注意：33/34 个用例只能说明小语料一致，不能说明已经“完全 POSIX”。

## 1. 架构与模块职责

```text
src/main.c       入口：-c / 脚本 / stdin / 交互 REPL
src/operate.c    执行器：展开、内建、外部命令、管道、重定向、控制流
src/parse_main.c 词法 + 递归下降 parser（TOKEN_T / INPUT / ctx ring）
src/parse_word.c 单词解析（WE_T）：引号、$var、$()、$(( ))、${...}
src/hash.c       哈希表
src/variables.c  变量作用域 / 数组 / 属性
src/process.c    进程表
src/signals.c    信号基础
src/operation.c  AST 类型定义（operation.h）
include/*.h      全部头文件
libs/memm.c      内存分配器（arena + xmalloc）
src/Selshline/     行编辑/终端实验代码（待并入 REPL）
```

- [ ] 明确各层错误处理约定（返回码、`VAR_ERR`、`shell_error`）
- [ ] 统一内存所有权：arena 生命周期、`argv` 释放、环境变量快照
- [ ] 为 parser / executor / expansion 增加可测试的内部接口
- [ ] 将 `src/Selshline` 的可复用部分抽成 `include` 接口并接入 REPL

## 2. 阶段一：完全对齐 POSIX sh

目标：通过 POSIX.1-2017 Shell Command Language 的逐节检查 + dash/busybox 差分。
参考：`man dash`、`man 1p sh`（若安装 posix-doc）、dash/busybox ash 源码。

### 2.1 词法与语法

- [x] 单词切片保留引号、转义、`$()`、`$((...))`、`${...}`
- [x] heredoc（`<<`、`<<-`，带引号/不带引号定界符）
- [x] 反引号命令替换
- [x] `{ ...; }`、`( ... )`
- [x] `case a|b)`、`;;`、`;&`、`;;&`
- [x] 函数定义 `name() compound-command`
- [x] `#` 注释、行续接
- [x] heredoc 位于命令替换 / 复合命令内部
- [ ] heredoc 与 `\` 续行、`<<-` 行首 tab 的完整规则
- [x] `alias` 展开（命令位置，含递归保护）
- [ ] 保留字仅在合适上下文识别（`in`、`do`、`esac` 等）
- [ ] 语法错误信息与恢复位置

### 2.2 展开

- [x] 参数展开基础：`${x}`、`${#x}`、`${x:-w}`、`${x:=w}`、`${x:?w}`、`${x:+w}`、`${x#p}`、`${x##p}`、`${x%p}`、`${x%%p}`
- [x] 字段分割（IFS）、赋值上下文不分词
- [x] `"$@"` 多词展开 / `$*`
- [x] 路径名展开（globbing）与 `set -f`
- [x] 命令替换、算术展开
- [x] 波浪号 `~`
- [x] `~user`
- [ ] glob 与引号混合的逐字符规则
- [x] IFS 非空白分隔符的完整空字段规则
- [x] `$@` 与其他展开混合的细粒度规则
- [x] `${x:?w}` 的错误退出行为与诊断格式
- [ ] 未设置 vs 空值（`-` 与 `:-`）的完整区别
- [x] 算术表达式完整 POSIX/C 语法：赋值、三元、逗号、位运算、移位、`++/--`
- [ ] 算术中的变量赋值副作用
- [ ] 展开顺序：波浪号 → 参数 → 命令 → 算术 → 字段分割 → 路径名 → 引号移除
- [ ] `IFS` 为空、仅空白、含非空白字符的组合

### 2.3 执行、重定向与环境

- [x] 外部命令、函数、内建命令
- [x] `;`、`&&`、`||`、`!`、`&`、管道 `|`、`|&`
- [x] `>`、`>>`、`<`、`<>`、`2>`、`>&`、`<&`、`<<<`、`&>`、`&>>`
- [x] 子 shell、命令组、`if`、`for`、`while`、`until`、`case`
- [x] `$?`、位置参数、`shift`
- [x] 重定向顺序（`2>&1 >file` 与 `>file 2>&1`）
- [x] `exec` 不带命令时重定向持久化
- [x] 命令查找与 `hash` 内建
- [x] 函数定义与调用环境（`local` 帧、动态作用域、`return`）
- [x] 变量赋值与导出语义（shell 变量表 + exported/readonly 属性）
- [x] 特殊内建命令的赋值持久性
- [x] `set -a` allexport 语义
- [x] `command` / `builtin` 绕过函数查找
- [x] 管道每个阶段在子 shell 中执行
- [ ] `lastpipe` 选项
- [x] 管道退出状态、信号导致的 128+N
- [x] 作业控制：进程组、终端控制、`&`
- [x] 信号 trap 与 `SIGINT`/`SIGTERM`/`SIGCHLD`
- [x] `exec` 失败时的退出码（126/127）
- [x] 退出时的 EXIT trap

### 2.4 内建命令

- [x] `: true false echo cd pwd exit export unset test [`
- [x] `break continue return shift`
- [x] `set --`、`eval`、`trap ... EXIT`
- [x] `read [-r]`、`printf`、`.`、`exec`、`wait`、`command`、`type`、`umask`、`kill`
- [x] `getopts`
- [x] `readonly`
- [x] `alias` / `unalias`
- [x] `times`
- [x] `ulimit`
- [x] `unset -f`
- [x] `export -p` / `readonly -p`
- [x] `command -p`、`type -p` 等选项
- [x] `cd -P/-L`、`pwd -P/-L`
- [x] `umask -S`
- [x] `kill -l` 完整信号表
- [x] `test` 完整操作符：`-a -o \( \) -nt -ot -ef -t -b -c -p -S -g -k -L -h -O -G -N`
- [x] `printf` 完整格式：宽度/精度/标志、`*` 宽度、`%b`、缺失参数复用
- [x] `read` 无变量名时的行为、`read` 遇到 EOF 的返回值
- [x] `wait` 无子进程、指定 pid、作业号
- [x] `set` 无参数列出变量
- [x] `local`（bash 扩展，帧作用域）

### 2.5 选项

- [x] `set -e` errexit
- [x] `set -u` nounset
- [x] `set -x` xtrace
- [x] `set -f` noglob
- [x] `set -a` allexport
- [ ] `set -b` notify
- [x] `set -C` noclobber
- [x] `set -m` monitor
- [x] `set -n` noexec
- [x] `set -v` verbose
- [x] `set -o` 全部标准选项名
- [x] `set +o` 可重放输出
- [x] `set -o emacs` / `set -o vi`（基础 vi 模式）

### 2.6 特殊参数

- [x] `$? $! $# $0 $@ $* $1..$9 $$ $-`
- [ ] `$@`/`$*` 在引号与非引号下的完整组合
- [x] `$0` 在脚本/`-c`/函数中的规则

### 2.7 POSIX 测试与验收

- [ ] 扩充差分语料到至少 150 个 POSIX 用例（当前 75，三方参考全过）
- [x] 对 dash 与 busybox ash 同时差分
- [ ] 逐节对照 POSIX 规范建立 checklist
- [ ] 错误路径测试（语法错误、未找到命令、重定向失败、算术错误）
- [ ] 泄漏/越界检查（ASan/UBSan 或 valgrind）


- [x] `PS1` / `PS2` / `PS4`（提示符、续行、xtrace 前缀）
- [x] `echo` XSI 反斜杠转义（与 dash 一致）
- [x] `.` 在 `PATH` 中查找并传递位置参数
- [x] `umask` 符号模式
- [x] 子 shell 中 trap 重置
- [x] 复合命令后的重定向（`{ ...; } >file`、`while ... done <<EOF`）

## 3. 阶段二：对齐 bash

> 在 POSIX 稳定后按使用频率推进；不追求 100% bash。

### 3.1 语言特性

- [x] 数组基础：普通/关联数组存储、`a=(...)`、`a[i]`、`${a[@]}`、`${#a[@]}`、`${!a[@]}`、`unset a[i]`、`read -a`、`declare -a/-A`
- [ ] 数组剩余：切片 `${a[@]:1:2}`、`${a[@]:-default}`、完整关联数组语义
- [x] `[[ ... ]]` 条件表达式（字符串/文件/数值/模式/`=~`、`&& || !` 括号）
- [x] `(( ... ))` 算术命令、`for ((;;))`
- [x] `local`、`declare`、`typeset`
- [x] 大括号展开 `{a,b}`、`{1..3}`（含步长、零填充、嵌套）
- [x] 进程替换 `<(...)`、`>(...)`
- [x] `$'...'`、`$"..."` 引号形式
- [x] 扩展参数展开 `${x/pat/rep}`、`${x//pat/rep}`、`${x:off:len}`、`${!x}`、`${!a[@]}`
- [x] `$RANDOM`、`$SECONDS`、`$PIPESTATUS`
- [ ] `$LINENO`、`$BASH_SOURCE`
- [ ] `select`、`coproc`（AST 已有，执行器未实现）
- [x] `printf -v`
- [ ] `time`
- [x] `read` 扩展：`-a -p -n -N -t -d -u -s`
- [x] `shopt` 框架与 `nullglob failglob dotglob`
- [ ] `extglob globstar nocaseglob lastpipe`
- [x] `set -o pipefail`
- [ ] `set -o history`
- [x] `source`
- [x] `mapfile`/`readarray`
- [x] `fc`
- [x] `pushd/popd/dirs`、`history`
- [ ] `disown`
- [ ] `complete` / `compgen` / 可编程补全
- [ ] bash 风格别名与历史

### 3.2 bash 选项对齐

- [x] `shopt` 框架与 `-s/-u/-q/-p` 查询
- [ ] 每个已实现特性都提供对应 `shopt` / `set -o` 开关
- [ ] 选项冲突与优先级规则

## 4. 阶段三：现代化交互功能

> 行编辑目前在 `src/lineedit.c` 实现；`src/Selshline` 仍是独立实验代码。所有交互功能由 `setopt` 控制。

### 4.1 行编辑

- [x] REPL 行编辑（`src/lineedit.c`，尚未并入 Selshline）
- [x] 光标移动、删除、历史浏览、多行编辑
- [x] Emacs 默认键位、基础 vi 命令模式、`setopt vim` 扩展模式
- [x] 自定义键绑定（`bind -x` 控制键）
- [x] 提示符渲染：`PS1`/`PS2`/`PS4` 展开（`\h \w \$` 等）
- [x] 提示符颜色、退出码、git 状态（经 PROMPT_COMMAND 与 PS1 展开）

### 4.2 补全

- [x] 命令名（内建/函数/`PATH`）
- [x] 文件名/目录
- [x] 变量与 `${...}`
- [x] 上下文感知（重定向、选项、参数）
- [x] 多候选列表
- [ ] 候选菜单
- [ ] 模糊匹配
- [ ] 大小写不敏感

### 4.3 Autosuggestions

- [x] 基于历史的灰色建议
- [ ] 基于补全的建议
- [ ] 模糊匹配
- [x] 接受快捷键（右箭头 / Ctrl-E）

### 4.4 语法高亮

- [x] 命令、字符串、变量、重定向、错误位置
- [ ] 主题与颜色配置
- [x] 增量高亮（编辑时实时更新）

### 4.5 历史

- [x] 历史文件与持久化
- [x] 去重、去空行、增量追加
- [ ] 反向搜索（Ctrl-R）
- [ ] 多会话共享

## 5. 选项系统

> 原则：每对齐一个功能，就同时对齐它对应的选项；现代化功能统一由 `setopt` / `unsetopt` 管理。
> 标准选项继续兼容 `set -o` 与 `shopt`，新选项不占用标准名称。

### 5.1 标准选项（POSIX / bash 对齐）

见 2.5 与 3.2。要求：`set -o name`、`set +o name`、`set -o`（列出）、`set +o`（可重放）、非法选项报错。

### 5.2 现代化选项（`setopt` 管理）

选项框架：

- [x] `setopt` 无参数：列出已启用选项
- [x] `setopt -a`：列出全部选项及状态
- [x] `setopt NAME` / `unsetopt NAME` / `setopt noNAME`
- [ ] 值型选项：`setopt NAME=value`
- [x] 未知选项报错
- [ ] 近似建议
- [ ] 配置文件持久化（`.selshrc` / `setopt` 输出可重放）

选项清单：

- 行编辑：`lineedit`、`emacs`、`vi`、`vim`（扩展 vi：操作符/计数/yank/paste/undo/visual）、`multiline`、`beep`、`histverify`
- 补全：`complete`、`complete_command`、`complete_path`、`complete_var`、`complete_menu`、`complete_list`、`complete_fuzzy`、`complete_case`
- Autosuggestions：`autosuggest`、`autosuggest_history`、`autosuggest_completion`、`autosuggest_fuzzy`、`autosuggest_accept`
- 高亮：`highlight`、`highlight_command`、`highlight_string`、`highlight_var`、`highlight_redir`、`highlight_error`、`highlight_theme`
- 历史：`history`、`sharehistory`、`histappend`、`histignoredups`、`histreduceblanks`、`incappendhistory`、`histsearch`
- 提示符：`promptsubst`、`promptsp`、`promptgit`
- 其他：`autocd`、`cdspell`、`correct`

## 6. 性能与实现借鉴

> 目标：性能极致，同时保持 bash 兼容。
> 许可证：本项目 GPLv3。可以学习思路与算法；复制代码前仍需确认许可证兼容性。
> - dash：BSD 类许可证，兼容
> - yash：GPLv2+（若权利人以 “+” 声明，可升级到 GPLv3）
> - Oils / ysh：Apache-2.0，与 GPLv3 兼容
> - busybox：GPLv2-only，不能直接并入 GPLv3 代码，只借鉴思路

### 6.1 从 dash 学

- [ ] 紧凑的 word / 节点表示，减少每个 token 的元数据
- [ ] 热路径少分配、少拷贝，字符串尽量原地处理
- [ ] 内建命令不 fork
- [ ] 小而可预测的执行路径，避免通用容器滥用
- [ ] 字段分割与展开一体化，避免生成上百万个中间字符串
- [ ] 解析与执行之间的数据表示尽量扁平

### 6.2 从 ysh / Oils 学

- [ ] 清晰分层：lexer → parser → word evaluation → executor
- [ ] 值表示与内存模型（字符串、列表、字典的紧凑表示）
- [ ] 大规模 spec 测试与跨 shell 对照的方法
- [ ] profile 驱动的优化流程与基准纪律
- [ ] parser 的错误恢复与诊断信息
- [ ] 语法与语义扩展的可维护组织方式

### 6.3 从 bash 学

- [ ] `lastpipe`、管道中执行内建
- [ ] 历史展开、可编程补全、readline 行为
- [ ] 选项语义与兼容边界
- [ ] 大脚本（如 `configure`）上的健壮性

### 6.4 具体工程任务（按收益排序）

- [ ] 变量查找：作用域链 + 哈希表（当前是线性链表）
- [ ] `BUF` / `ARGV` / `WORD_T` 小对象内联或池化，减少每命令 `malloc`
- [ ] 字段列表切片化：`$@`、命令替换结果不立即复制成大量堆字符串
- [ ] 算术表达式缓存：同一 AST 不重复 parse
- [ ] 内建命令分派改成哈希 / switch，替代长 `strcmp` 链
- [ ] `lastpipe` 与减少 fork
- [ ] 每轮优化后用固定 CPU、多轮中位数验证，避免噪声误判

### 6.5 性能基线（`test.sh`，100 万次循环）

- dash：约 1.6s
- selsh：约 4.3s
- bash：约 5.9s
- yash：约 6.5s
- osh：约 11.5s
- ysh：约 0.07s（执行模型与重定向条件不同，仅作上限参考）
- 内存峰值：selsh 约 84MB（dash 约 25MB，bash 约 94MB）
- [ ] 短期目标：追平 dash（< 1.8s）
- [ ] 长期目标：逼近 ysh 的数量级

## 7. 测试策略

- [x] 小型差分语料（bash / sh）
- [x] dash、yash 已安装并纳入 POSIX 参考（各 33/33）
- [x] 建立 `tests/`：POSIX、bash、选项、交互（pty）四类
- [x] `make test` 一键运行
- [x] 对 dash 与 busybox ash 同时差分
- [ ] 每个选项都有对应的行为测试
- [ ] bash 差分仅覆盖“已声明支持”的子集
- [ ] 内存错误测试（ASan/UBSan/valgrind，视环境而定）
- [x] 交互测试使用 `script`/pty

## 8. 已知偏差（记录在案）

- glob 与引号混合已改为“值 + 模式”双轨，但极端组合仍未完全验证
- `$@` 与其他展开混合时的少数规则近似
- `set -e` 已覆盖常见上下文，但尚未经过形式化规范逐条验证
- `printf` / `test` / `kill -l` 仍有未覆盖的格式和操作符
- `set -o vi` / `setopt vim` 尚未覆盖完整键位与 text objects
- `src/Selshline` 是独立子构建，尚未并入主 shell
- 关联数组与数组切片仍有未覆盖语义
- `extglob`、`globstar`、`nocaseglob`、`lastpipe` 未实现
- `$RANDOM`、`$SECONDS`、`$LINENO`、`$PIPESTATUS` 等特殊变量未实现
- `select`、`coproc` 的执行器未实现


- [x] `ENV` 启动文件（交互式）
- [x] `jobs` 的 `+/-` 标记与 `-l/-p`
- [x] `fc`
- [x] `set -o vi` / `emacs`：emacs 默认键位 + 基础 vi 命令模式
- [x] `setopt vim`：扩展 vim 模式（`dw/cw/yy`、计数、yank/paste、undo、visual）
- [ ] 形式化 POSIX 一致性测试套件

## 9. 目标与非目标

目标：
- [ ] 完全兼容 bash（最终目标，包括 `shopt`、可编程补全、历史语法等）

非目标：
- Windows / 非 POSIX 平台
- 与 zsh 的完整兼容
