# Selsh

**A Bash-compatible modern interactive shell.**

Selsh aims to behave like Bash where it matters, while offering a more modern interactive experience.

## What is Selsh

Selsh is a shell project for interactive use and script execution. Its primary
contract is Bash compatibility: when a script or an interactive behavior is
already defined by Bash, Selsh should follow it unless an explicit option says
otherwise.

The project is in early development. Anything not documented as implemented
below is `Planned` or `[TODO: ...]`; this README does not claim features that do
not exist yet.

Naming: Selsh is not an acronym. The name comes from the Esperanto root
*ŝel-* ("shell"), compressed to *sel* and combined with *sh*.

- Command name: `selsh`
- User configuration: `~/.selshrc`
- Environment variable prefix: `SELSH_*`
- Repository: `BiaoZyx/selsh`

## Design goals

1. **Bash compatibility first.** Match Bash behavior as closely as practical,
   especially for scripts and interactive semantics. Bash compatibility is a
   core goal, not a claim of complete compatibility.
2. **A modern interactive experience.** Line editing, completion, suggestions,
   highlighting and similar conveniences should feel current.
3. **Explicit feature switches.** zsh-style or other-shell features are enabled
   through explicit options rather than being silently mixed into the default
   behavior.
4. **Extensibility and configurability.** Behavior should be adjustable through
   a small, documented set of options and configuration files.
5. **Responsive interaction and startup.** Low startup latency and responsive
   interactive use are design targets. No performance advantage is claimed
   until it is measured with benchmarks.

## Compatibility model

- Bash is the reference for default behavior. Where Selsh differs, the
  difference should be documented and, where possible, selectable.
- A stricter POSIX mode is planned for scripts that want minimal shell
  behavior.
- Other-shell features (for example zsh-style options) are opt-in and live
  behind named switches.
- Selsh does not claim full Bash compatibility. A compatibility claim requires
  a passing test matrix, and that matrix is still `[TODO: ...]`.
- Unimplemented or divergent behavior is tracked as `Planned` or `[TODO: ...]`
  rather than described as working.

## Feature switches

The flag names below are **illustrative** and `Planned`; they show the intended
shape of the option model, not current behavior.

| Flag | Status | Description |
| --- | --- | --- |
| `--bash-compat` | Planned | Default Bash-oriented behavior. Intended to be the baseline mode. |
| `--zsh-compat` | Planned | Opt in to a set of zsh-style interactive and expansion options. |
| `--posix` | Planned | Stricter POSIX `sh` behavior for portable scripts. |
| `--no-rc` | Planned | Skip user startup files. |
| `--rc <file>` | Planned | Use an explicit startup file instead of `~/.selshrc`. |

Individual options may also be exposed at runtime as `[TODO: option syntax]`.

## Installation

There is no published package, release channel or installation command yet.

```sh
# [TODO: build instructions]
# [TODO: install instructions]
```

Supported platforms, build dependencies and toolchain requirements are
`[TODO: ...]`.

## Quick start

```sh
# [TODO: build]
# [TODO: run]

selsh            # start an interactive session [TODO: confirm]
selsh script.sh  # run a script [TODO: confirm invocation forms]
```

Until the build and invocation documentation exists, treat the commands above
as placeholders.

## Configuration

- **User configuration:** `~/.selshrc`, read at startup
  `[TODO: startup rules, login vs interactive behavior]`.
- **Environment variables:** variables prefixed with `SELSH_*`
  `[TODO: list of recognized variables]`.
- **Precedence:** command-line options, environment, and configuration files
  `[TODO: define precedence]`.
- **Other startup files:** `[TODO: /etc/selsh* or similar]`.

## Examples

Interactive usage is the intended focus, but the concrete syntax is still
being defined.

```sh
# [TODO: example of a real interactive session]

# [TODO: example ~/.selshrc with implemented options only]
```

Compatibility toggles, when implemented:

```sh
selsh --bash-compat   # Planned
selsh --posix         # Planned
selsh --zsh-compat    # Planned
```

## Status and roadmap

**Status: early development.** No stability or compatibility guarantee yet.

Planned work:

- Bash-compatible parsing and execution for scripts and interactive use.
- Explicit compatibility and feature switches.
- Modern interactive editing, completion, suggestions and highlighting.
- A documented configuration model (`~/.selshrc`, `SELSH_*`).
- A compatibility test matrix and regression suite.
- Startup-time and interactive-latency benchmarks.

See `[TODO: roadmap document]` for details.

## Testing and compatibility matrix

No compatibility matrix has been published yet.

| Target | Status | Notes |
| --- | --- | --- |
| Bash compatibility suite | `[TODO: ...]` | No results to report. |
| POSIX mode | Planned | Requires a dedicated test suite. |
| Interactive behavior | `[TODO: ...]` | Ideally tested through a pty harness. |
| CI | `[TODO: ...]` | No CI status is claimed. |

## Contributing

Contributions are welcome.

- Read `[TODO: CONTRIBUTING.md]` first.
- Keep behavior changes covered by tests where possible.
- Document any intentional difference from Bash.
- Use the issue tracker at https://github.com/BiaoZyx/selsh.

## License

`[TODO: LICENSE]`

---

## 中文摘要

Selsh 是一个以 Bash 兼容为核心目标的现代交互式 shell，命令名为 `selsh`。
用户配置位于 `~/.selshrc`，环境变量统一使用 `SELSH_*` 前缀，仓库名为 `selsh-shell`。
设计目标包括：兼容 Bash 行为、提供现代交互体验、通过显式开关启用 zsh 风格等特性、保持可扩展与可配置，并关注启动延迟和交互响应（性能优势需基准测试支持）。
`--bash-compat`、`--zsh-compat`、`--posix` 等开关目前只是计划中的示例，尚未实现。
项目处于早期开发阶段，未实现的功能均标注为 Planned 或 TODO。
名称并非缩写，来自世界语词根 *ŝel-*（shell）。
测试矩阵与许可证仍待补充。
