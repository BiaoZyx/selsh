# External shell test suites

Selsh is checked against other shell implementations using their own test
suites. The checkouts live outside this repository (default:
`/home/xue/Project/other_git`). The suites are run **in place**; no test code is
copied into this GPLv3 repository.

| Suite | Path | License | Runner |
| --- | --- | --- | --- |
| yash | `yash/tests` | GPLv2+ | `run-test.sh` |
| GNU bash | `gnu_bash/tests` | GPLv3 | `run-all`, `run-<name>` |
| ksh93 | `ksh93/src/cmd/ksh93/tests` | EPL-2.0 | `shtests` |

## yash: POSIX suite

- 122 files named `*-p.tst` are POSIX tests; `*-y.tst` are yash-specific.
- Run them against Selsh with:

  ```sh
  tests/yash-posix.sh [yash-tests-dir] [file-pattern]
  ```

- Each file is run through yash's `run-test.sh`, which accepts any shell as
  the testee. Results are parsed from the generated `.trs` files.
- A per-file timeout is used (`TIMEOUT`, default 120s) because some tests wait
  on a control terminal.
- Last full run (122 files): **2857 passed, 0 failed, 4827 skipped**.
  Skips are mostly tests that require a control terminal, job control, or a
  particular shell configuration.

## GNU bash: bash test suite

- 74 `*.tests` scripts, 81 `run-*` drivers, plus `.right` expected outputs and
  `.sub` fixtures.
- The drivers honor `THIS_SH`:

  ```sh
  cd gnu_bash/tests
  THIS_SH=/home/xue/Project/selsh/build/selsh sh run-array
  THIS_SH=/home/xue/Project/selsh/build/selsh sh run-all   # long
  ```

- These tests assume many bash extensions. Failures are expected and should be
  triaged per test rather than treated as a compatibility score.
- License: GPLv3, so copying tests into this repository would be compatible,
  but running them in place keeps this repository focused.

## ksh93: ksh test suite

- 57 `*.sh` test files driven by `shtests`.
- License: **EPL-2.0**, which is not compatible with this repository's GPLv3.
  Do not copy these files into this repository; run them only in the external
  checkout.
- The tests assume ksh93 and its `_common` helper. Adapting any of them to
  Selsh is `[TODO: ...]`.
- The upstream build invokes them from `src/cmd/ksh93/tests/shtests`.

## Manifest

No external test files are vendored here. The paths and counts above describe
the external checkouts; the only runner in this repository is
`tests/yash-posix.sh`.
