# Contributing to n2t

Submit changes only through GitHub pull requests against `main`. Contributions follow the [license of each file](LICENSING.md), including GPLv3 for the core and official apps and LGPL-3.0-only for the plugin SDK. Preserve third-party terms and notices.

## Designing a change

Read the [product vision](docs/product.md) before adding a feature that crosses process boundaries. In the full tree, identify the relevant [roadmap item](https://github.com/hugoocoto/n2t/blob/main/ROADMAP.md). Record what runs on the destination host, what input and drawing cross the connection, and what happens to other viewers sharing the app.

For new integration points, demonstrate how a separately distributed component could use the interface. Include a local example, an SSH example and a failure case. Keep existing clients usable during migration and label proposed protocol changes separately from implemented messages. Update the affected `docs/guide.md`, `ROADMAP.md`, `docs/paper/n2t-paper.typ` and `docs/rfc/n2t-protocol.typ` alongside behavior or wire changes.

## Clone and build

Clone the public repository with submodules (in a path without spaces) and install the [build prerequisites](docs/guide.md#quick-start):

```sh
git clone --recursive https://github.com/hugoocoto/n2t
cd n2t
make -j4 programs
make -j4 test
```

If you start from `n2t-source.zip` (which omits Ghostty, the roadmap, paper and PDFs), extract it and fetch the Ghostty commit recorded in `thirdparty/ghostty.revision`.

```sh
unzip n2t-source.zip && cd n2t-source
git init -q thirdparty/ghostty
git -C thirdparty/ghostty fetch --depth 1 https://github.com/ghostty-org/ghostty.git "$(cat thirdparty/ghostty.revision)"
git -C thirdparty/ghostty checkout -q FETCH_HEAD
make -j4 programs
make -j4 test
```

Run the baseline tests, add a focused regression test and rerun the suites after your change. Use native C or C++ for the core, first-party plugins and benchmarks. Examples in `examples/` and optional sidecars in `contrib/` may use any language.

Linux CI builds the core, runs the headless tests and checks the executable ZIP. macOS CI builds the core and runs the portable tests. The Termux job builds the headless apps and runs the portable tests in an x86_64 container. Run `make test` locally for desktop coverage and `make smoke-picker smoke-ssh-cli` for local and SSH folder launches.

See [Packaging](docs/guide.md#packaging) for release archive contents and manifest requirements. Use the full Git tree for `make docs`, `make smoke`, `make test-bench-native`, the archived codec comparison and `make dist`.

For performance-sensitive work, run `make -j4 benchmarks` and compare the affected native workload on both versions with identical hardware, build flags and inputs. Report the command, environment, sample count and before/after numbers with units, such as median latency and peak memory. Investigate noise and fix regressions before submission.

## Submit a change

Use [Conventional Commits](https://www.conventionalcommits.org/) for every commit, for example `fix(term): restore the cursor after reconnect`. CI checks all commits in each push and pull request with commitlint’s conventional preset, including merge commits.

Stage only intended files by name. Never force-add build outputs, local settings or reports. Review `git diff --cached` and commit each logical change separately on a linear branch off `main`.

Open a focused GitHub pull request against `main`. Include the base commit, problem, approach, test commands and results, any skipped checks and performance evidence. List affected [expected behavior](docs/expected-behavior.md) row IDs with the host and result for each.

### Review a pull request

Before merging, the maintainer reviews the changes, runs `git diff --check origin/main...HEAD` and runs `make -j4 test` alongside any affected regression tests and benchmarks.
