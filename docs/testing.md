# Testing

How to run the test suites, the behavioral evaluation and the measurement
tools, and how CI selects them. Build and style rules are in
[CONTRIBUTING.md](../CONTRIBUTING.md).

## Common cases

The suite needs no API key or network. Iterate on the debug tree; the release
tree links with LTO, which makes incremental linking slower. Build the web
bundle before configuring or rebuilding the native binary so embedded-asset
checks see the current bundle. Run these steps sequentially:

```sh
(cd web && npm ci && npm run build)
cmake --preset dev
cmake --build --preset dev --parallel
```

`.github/dev.sh` is the quick loop: it builds the same `dev` preset (the
debug build with Ninja, in `build/dev`) and runs the narrowest test.

| To check | Run | About |
| --- | --- | --- |
| unit tests by name, rebuilt first | `.github/dev.sh unit Approval` | seconds |
| integration tests by name, rebuilt first | `.github/dev.sh int review` | seconds |
| browser specs in Chromium, bundle rebuilt first | `.github/dev.sh web tests/turn-controls.spec.js` | the build + the specs |
| one unit test area | `build/dev/uagent_tests -k Activity` | seconds |
| one unit test | `build/dev/uagent_tests --test TestActivitySessions` | seconds |
| one integration test | `python3 tests/integration.py build/dev/uagent --test test_plain_turn` | seconds |
| integration tests by name | `python3 tests/integration.py build/dev/uagent -k compaction` | seconds |
| a web edit | `npm test` and `npm run typecheck` in `web/` | seconds |
| one web spec in a browser | `npm run build`, then `npm run test:spec -- tests/phone-layout.spec.js` in `web/` | build + the spec |
| a docs edit | `python3 tests/docs_test.py` | seconds |
| the native and integration suites | `ctest --preset dev` | minutes |
| web work before a push | `npm run test:browser` in `web/` (both browsers) | minutes |
| what only CI's compilers and linters report | `.github/ci-local.sh` | minutes; incremental after the first run |

The specs need Playwright's own browsers, once: `npx playwright install
chromium webkit` in `web/`. An installed Chrome is not a stand-in: sheet
clicks into its sandboxed frames are dropped now and then, and the canvas
specs fail in it.

Every spec runs in Chromium. A spec runs in WebKit as well when its file has
the line `// @webkit`.

Style checks (clang-format, cpplint, clang-tidy, Ruff, Biome) are
in [CONTRIBUTING.md](../CONTRIBUTING.md); [CI](#ci) lists what a pull request
runs beyond them.

## Hermetic suite

```sh
ctest --preset dev                      # everything, six tests at a time
ctest --preset dev -R '^core$'          # one CTest by name
```

The source contracts (`tests/ci_changes_test.py`, `tests/boundary_test.py`,
`tests/egress_test.py`, `tests/wire_contract_test.py`), the docs check
`tests/docs_test.py` and the measurement self-tests run in `.github/lint.sh`.
`egress_test.py` fails when the source names an outside host that
[SECURITY.md](../SECURITY.md#what-leaves-the-machine) does not list.

Test presets exist for `dev`, `sanitize`, `tsan` and `coverage`.

| CTest name | Covers |
| --- | --- |
| `core` | C++ unit tests (`tests/unit/`, binary `uagent_tests`) |
| `integration_runtime`, `_tools`, `_ui`, `_providers`, `_mcp`, `_agents`, `_sandbox` | end-to-end cases against the real binary with a scripted HTTP provider and a PTY (`tests/integration_<group>.py` or `tests/integration_<group>/`); `runtime` and `agents` each run in three processes |
| `integration_web`, `integration_management` | native web host; `web` runs in three processes |
| `behavior_eval` | scenario scores against the committed baseline |
| `reference_docs` | the generated pages in `docs/interfaces/` against the binary's registries |
| `benchmarks` | native micro-benchmarks; only with `UAGENT_BUILD_BENCHMARKS=ON` |

`reference_docs` fails when `docs/interfaces/settings.md`, `cli.md`,
`tool-schemas.md` or `limits.md` differs from what the binary's setting,
flag, command and tool registries and `include/core/limits.h` give. After
changing one, regenerate the pages and commit them:

```sh
python3 tests/reference_docs.py build/dev/uagent --write
```

`tests/docs_test.py` needs no build. Over `docs/`, the root and folder
READMEs, SECURITY and CONTRIBUTING it checks that every relative link and
anchor resolves, that every `UAGENT_*` variable, `--flag`, `/api/` route and
`k` constant in a code span appears in the tracked source, and that every
repository path in a code span is tracked. Generated pages are skipped.
`.github/lint.sh` runs it.

`tests/fixtures/` holds the provider route contract, saved sessions, the
stand-in Chrome and Xvnc (`browser_runtime.py`) and an SSH relay;
`tests/package_contents.py` validates a release archive and its bundled skill
tree.

### Selecting cases

Both runners take `--list`, `--test NAME` (exact) and `-k SUBSTRING`. The
integration runner also takes `--group` and `-j`, and accepts `--test` and
`-k` more than once:

```sh
build/dev/uagent_tests --list
python3 tests/integration.py build/dev/uagent --group runtime --list
python3 tests/integration.py build/dev/uagent --group tools -j 8
python3 tests/integration.py build/dev/uagent -j 8      # every group
```

The groups are `runtime`, `tools`, `ui`, `providers`, `mcp`, `agents`,
`sandbox`, `web` and `management`; `--list` prints each case with its group.

- A new top-level `test_` function in a group's module registers itself.
- Each case has its own deadline; `UAGENT_TEST_TIMEOUT_SCALE` multiplies the
  deadlines on slow or instrumented builds.
- A failing case does not stop the run; the failures are listed at the end.
- A failed case is not run again, here or in the browser suite: one that
  passes only sometimes has found a race, in the test or in the app.
- `-j N` runs the selection in N processes. Every case has its own home and
  ports; runtime depends on the machine, build and selected cases.

### Sanitizers, coverage and fuzzers

```sh
cmake --preset sanitize && cmake --build --preset sanitize --parallel
ctest --preset sanitize                   # ASan and UBSan

cmake --preset tsan && cmake --build --preset tsan --parallel
ctest --preset tsan -R '^(core|integration_(runtime|tools|web))$'

cmake --preset coverage && cmake --build --preset coverage --parallel
ctest --preset coverage -R '^(core|integration_.*)$'
```

Runtimes have no stderr, so each process writes its sanitizer report to
`build/sanitize/report.*` or `build/tsan/report.*`. Instrumented runs need
longer deadlines; CI sets `UAGENT_TEST_TIMEOUT_SCALE=6` for both sanitizer
jobs.

The SSE and input-decoder fuzzers need Clang:

```sh
CC=clang CXX=clang++ cmake --preset fuzz
cmake --build --preset fuzz --parallel
cp -r tests/fuzz/corpus /tmp/corpus      # libFuzzer writes into its corpus
build/fuzz/uagent_fuzz_sse -runs=1000 -max_len=8192 /tmp/corpus/sse
build/fuzz/uagent_fuzz_input_decoder -runs=2000 -max_len=4096 \
  /tmp/corpus/input_decoder
```

The weekly `fuzz.yml` workflow builds each fuzzer, searches for five minutes
per fuzzer from the committed corpus, and uploads the corpus it reached.

## Web tests

Run from `web/`:

```sh
npm test                 # Node unit tests (tests/*.test.js)
npm run typecheck
npm run test:browser     # Playwright against a native host, both browsers
npm run test:spec -- tests/phone-layout.spec.js   # one spec: Chromium, no retry, stops at a failure
```

Which binary and bundle a browser test drives:

- `web/tests/fixtures.js` starts `tests/web_host.py` with
  `UAGENT_TEST_BINARY` (CI sets it), or by default `../build/dev/uagent`.
- Locally the host serves `web/dist` from disk, so a web edit needs
  `npm run build` but no rebuild of the binary. In CI it serves the bundle
  embedded in the binary, as a release does, and the sheet engine the build
  copied beside the binary (`share/uagent/sheet`).

How the tests are isolated:

- Each test owns its host, temporary HOME and folder, mock provider, pairing
  cookie and output directory, and waits on visible state or an API condition
  rather than a fixed delay.
- The Vite dev server used by `action.spec.js`, `doc-edit.spec.js`,
  `render-count.spec.js` and `transcript-tree.spec.js` takes a port derived
  from the checkout's path and never reuses a server already listening
  there, so a run cannot test another checkout's tree.

What a spec may assume about time:

- The composer sends and attaches nothing until the event stream has caught
  up. A Playwright click waits for its control to enable; `press("Enter")`,
  `setInputFiles` and a click scripted inside the page do not, and lose their
  input silently. Call `await online(page)` (`fixtures.js`) before the first
  of them, and again after a step that reconnects.
- A layer closed from the interface (a popover, a dialog) removes its history
  entry in a step back of its own. A spec that then navigates by
  `location.hash` first waits for `history.state?.layer` to be gone.
- Speed is recorded, not asserted: frame gaps across a reload go into an
  attachment (`reload-frame-gaps.json`) and never fail a run.
- The only fixed pauses are gestures: the long-press holds in
  `browser.spec.js`, and the pauses between the wheel and scroll steps in
  `scroll-stick.spec.js`.

Playwright has two projects. `chromium` runs every spec; `webkit` runs the
cross-browser selection in [playwright.config.js](../web/playwright.config.js),
including action admission and management flows. A failed test is not retried.
Four workers run locally and two in CI. Traces and screenshots of failures are
kept in `web/test-results`.

The README's stills, the
[slide workspace screenshot](images/workspace.png) and the
terminal-and-phone recording use Playwright against the fixture host. From
`web/`, set `UAGENT_TEST_BINARY` to a built native binary.

| Run | Writes |
| --- | --- |
| `npm run record -- readme` | `docs/images/remote-conversation.png`, `terminal-approval.png` and `phone-approval.png` |
| `npm run record -- files` | the slide workspace screenshot |
| `npm run record -- artifacts` | `docs/images/artifact-*.png`: a design system, a design, a sheet, a deck and a document |
| `npm run record -- terminal` | the GIF; requires ffmpeg |

The remote host is scripted in the recording. The Chrome still,
`docs/images/browser-sign-in.png`, is taken by hand, since the fixture
host has no browser service: the Browser pane of the container appliance
after **Take over**, on GitHub's sign-in page, with one placeholder login
saved in the profile.

## Behavioral evaluation

`benchmarks/eval.py` runs declarative scenarios from
`benchmarks/scenarios/*.json`: a folder fixture, a prompt, a scripted
provider and the checks that define a good run (answer, files read, forbidden
tools, model rounds, batch width, deduplication, cumulative request and result
size, folder immutability). Results are compared with
`benchmarks/baselines/hermetic.json`. `benchmarks/run_trace.py` holds the run
timing and trace aggregation.

```sh
python3 benchmarks/eval.py build/dev/uagent --check
python3 benchmarks/eval.py build/dev/uagent --scenario parallel_batch
python3 benchmarks/eval.py build/dev/uagent --update   # review the diff
python3 benchmarks/eval.py --self-test
```

- A scenario's `tier` is `regression` (gates the build) or `capability`
  (reported only; the eval suggests promoting it once it passes).
- `variants` and `variant_env` compare settings within one scenario, for
  example `read_volume` (250/500/1000-line reads). A `compacted` variant fails
  if it scores below its `control`.
- Reports include rounds, idle rounds, failure categories, context size,
  latency and usage.

The provider is scripted, so the evaluation measures the harness, not model
quality.

## Measurement tools

`benchmarks/session_metrics.py` summarizes real sessions from their journals
without retaining prompts or tool values: cohorts by `session.ready`
provenance (a journal without it is not reported), failed-call recovery, repeats,
argument issues, activity polls and turn outcomes.

```sh
python3 benchmarks/session_metrics.py --since 2026-08-01
python3 benchmarks/session_metrics.py --cohort ID --json /tmp/sessions.json
```

## CI

`.github/workflows/ci.yml` runs on pull requests, pushes to `master`, weekly
and by hand. `release.yml` also calls it for a tag whose commit has no
passing `master` run with live artifacts.

On a pull request, [changes.py](../.github/changes.py) selects the jobs and
legs by the paths changed: documentation alone runs `lint`, the web client
adds the web jobs, and anything else adds the native jobs, with the slowest
legs (ThreadSanitizer, the remote bundle, Linux ARM64, the container image)
only where their paths call for them. A push to `master` runs every build and
the remote bundle, which a release promotes; scheduled and manual runs run
everything, `coverage` included. [ci.yml](../.github/workflows/ci.yml)
defines what each job runs.

The build jobs reuse compiled objects through ccache
(`.github/actions/native-setup`), saved once per state of the headers and
build files. A newer push to a pull request cancels the older run; runs on
`master` are never cancelled, so each merge is tested as it landed.

The `master requires CI` ruleset requires `CI result`, so a red run blocks a
merge. When a pull request stacked on another's branch is pushed together
with it, GitHub sends two events: the first run is cancelled within seconds
and its `CI result` reads failed. CodeQL runs in its own workflow
(`codeql.yml`) on pushes to `master` and weekly.

## Guidelines

Keep tests proportional: pure helpers get focused unit tests, and externally
visible behavior gets one hermetic integration path. Do not repeat a contract
across unit, integration and live layers. Never put secrets in prompts,
fixtures, reports or failure output.

A test passes or fails the same way on a slow machine:

- Wait for the event (a reply row, a state, a file), never for a duration,
  and not for the echo of what the test itself typed.
- A deadline only bounds a wait. Use the shared ones (`budget()` in
  `tests/integration_support.py`; `timeout` and `expect.timeout` in
  `web/playwright.config.js`) and name a longer one only where a step is
  known to be long.
- A command that stands for "still running" outlasts the test (`sleep 60`),
  and the test stops it.
- The runtime's own request and stream timeouts are hang guards in tests. A
  case about a timeout sets it itself; no other case may depend on one
  firing.
- After a look at state, act on it only if a refusal is handled: the state
  may have moved on.
- Text expected in the terminal's working row must fit it at any elapsed
  time: the row clips its label to the columns its counters leave.
