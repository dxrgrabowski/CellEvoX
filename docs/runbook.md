# Runbook

Canonical commands and environment facts. Rationale for the rules lives in
[AGENTS.md](../AGENTS.md) and [ADRs](adr/README.md).

All examples below are Bash on Linux/macOS. On native Windows, use WSL/Docker
or a Visual Studio build (executables land under `bin/Release`); the benchmark
helpers import the Unix-only `resource` module.

## Build

CMake source directory is `CellEvoX`. Both `CellEvoX` and `CellEvoXTests` are
always defined — there is no GUI option and no Qt dependency.

Prerequisites: a C++23 compiler, CMake >= 3.16, spdlog, Eigen3, TBB,
nlohmann_json >= 3, and Python 3 development headers with NumPy. Catch2 is
fetched by `FetchContent` at configure time.

```bash
cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release
cmake --build build --target CellEvoX CellEvoXTests -j
```

Portable/Docker builds must disable host-specific SIMD:

```bash
cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release -DCELLEVOX_NATIVE_OPTIMIZATIONS=OFF
```

Configure requires Python 3 development headers and NumPy. Fresh configure
fetches Catch2 via `FetchContent`, so the first run needs network or a warm cache.

### Native build outside the DevContainer

Outside the DevContainer, point CMake at the interpreter the binary should embed;
a local `.tools/env` Python 3.12 toolchain works:

```bash
.tools/env/bin/python -m venv --system-site-packages .venv
.venv/bin/pip install -r CellEvoX/scripts/requirements-visualization.txt
cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release \
  -DPython3_EXECUTABLE="$PWD/.venv/bin/python"
```

## Run with Docker

The image includes a Release binary built with
`-DCELLEVOX_NATIVE_OPTIMIZATIONS=OFF` and the Python visualization dependencies.
From the repository root, copy the example config into a directory you can
write to, then mount that directory and run the simulator with your host UID
and GID so you own the output files.

```bash
mkdir -p output-docker
cp quick_config.json output-docker/
docker run --rm --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/output-docker,target=/work" --workdir /work \
  ghcr.io/dxrgrabowski/cellevox:main \
  CellEvoX --config quick_config.json --postprocess exports
```

`quick_config.json` sets `output_path` to `./output`, so the run directory lands
under `output-docker/output/` on the host. For your own configs, keep
`output_path` relative to `/work` or use an absolute path inside `/work` to
preserve the results after the container exits.

## Runtime environment

Post-processing needs Python `matplotlib`/`numpy`/`pandas`/`networkx` and
`pyfish` (`CellEvoX/scripts/requirements-visualization.txt`); `ffmpeg` enables
MP4 output (GIF otherwise); PyVista is optional for 3D replay. Set
`MPLCONFIGDIR` in headless containers.

`CELLEVOX_TBB_THREADS` and `--threads` cap TBB inside a process. Keep the number
of concurrent runs times threads per run near the core count; oversubscription
dominates any gain.

`statistics/memory_log.csv` is sampled from `/proc/self/statm`, so memory
reporting is Linux-only and adds I/O; avoid frequent flushes in performance runs.

The binary locates plot scripts relative to the source tree and runs the Python
interpreter found at configure time; override it at runtime with
`CELLEVOX_PYTHON`.

## CLI

`CellEvoX` needs exactly one of `--config` or `--analyze`; the rest is optional.

| Flag | Effect |
| --- | --- |
| `--config <path>` | Run the simulation described by a JSON config. |
| `--analyze <path>` | Re-run post-processing on an existing run directory. |
| `--threads <n>` | Cap TBB parallelism; overrides `CELLEVOX_TBB_THREADS`. |
| `--postprocess <full\|exports>` | Post-processing set; defaults to `full`. |
| `--help`, `-h` | Print usage. |

`exports` writes the CSV/GEXF result files without plots. `csv` is accepted as
an alias for `exports` but is not listed in `--help`. Unknown options print
usage and exit with status 1. `full` needs the Python plotting dependencies from
[Runtime environment](#runtime-environment); use `exports` for a headless first
result.

## First experiment

To verify your installation, run the [two-generation reference example](../examples/reference_run/)
and compare its exports with the checked-in outputs.

`quick_config.json` runs 10,000 steps at `tau_step 0.005`
(50 generations), with one statistics row and one population snapshot per
generation.

```json
{
  "simulation_mode": "stochastic",
  "seed": 42,
  "tau_step": 0.005,
  "initial_population": 1000,
  "env_capacity": 1000,
  "steps": 10000,
  "statistics_resolution": 1,
  "population_statistics_res": 1,
  "output_path": "./output",
  "mutations": [
    {"is_driver": true, "effect": 0.01, "probability": 0.0001, "id": 1},
    {"is_driver": false, "effect": -0.01, "probability": 0.01, "id": 3}
  ]
}
```

Required keys are `tau_step`, `initial_population`, `env_capacity`, `steps`,
`statistics_resolution`, `population_statistics_res`, `output_path` and
`mutations`; `seed` defaults to `42`. `simulation_mode` also accepts
`spatial_3d_capacity`. The removed `deterministic` mode (and legacy
`stochastic: false`) is rejected with an error naming the supported modes.
`verbosity` sets the log level: `0` is
off, `1` warnings only, `2` (default) info. The legacy boolean `stochastic: true`
is still accepted with a warning. A configuration is a JSON object and
`mutations` is an array of objects. The CLI and web API reject unknown keys
at the top level and in mutation entries, naming the offending key.

### Mutation count models

Each entry in `mutations` may set `count_model`; omitting it means `bernoulli`,
so existing configs are unchanged.

- `bernoulli` uses `probability` in `[0, 1]`. Bernoulli events from all types
  share one per-division trial against their summed probability, as before.
- `poisson` replaces `probability` with `lambda`, the mean number of events of
  that type per division. `lambda` must be finite and in `[0, 65536]`, and the
  summed `lambda` across all Poisson types must stay in the same range because
  `slot` is a `uint16`.

A run may mix both models. Each division draws one Bernoulli trial if any
Bernoulli type is present and one Poisson count at the summed rate if any
Poisson type is present. The Bernoulli event, if any, is written first (slot 0)
and Poisson events follow. All new mutations go to daughter A and their effects
are applied in that order; daughter B is an unmutated copy of the parent. A
Poisson count that would overflow the remaining slot capacity aborts the run
instead of wrapping.

For a hybrid run, replace the `mutations` array in `quick_config.json` with:

```json
"mutations": [
  {"id": 1, "is_driver": true, "effect": 0.01, "count_model": "bernoulli", "probability": 0.0001},
  {"id": 2, "is_driver": false, "effect": -0.01, "count_model": "poisson", "lambda": 2.5},
  {"id": 3, "is_driver": true, "count_model": "poisson", "lambda": 0.01,
   "effect_mode": "gamma", "effect_mean": 0.05, "effect_std": 0.02,
   "effect_direction": "positive", "effect_limit": 0.2}
]
```

Here id 1 uses Bernoulli and ids 2 and 3 use Poisson. A Bernoulli entry must
not carry `lambda`, and a Poisson entry must not carry `probability`.

### Mutation effects

Each entry in `mutations` accepts `effect_mode`. Omitting it means `constant`,
which uses `effect` exactly as before. Fields from either effect mode can
remain in the entry when switching modes in the web editor. `gamma` samples
one effect per mutation event:

```json
{
  "id": 4,
  "is_driver": true,
  "probability": 0.0001,
  "effect_mode": "gamma",
  "effect_mean": 0.05,
  "effect_std": 0.02,
  "effect_direction": "positive",
  "effect_limit": 0.2
}
```

The shape and scale are `k = (mean/std)²` and `θ = std²/mean`; each sample
`X ~ Gamma(k, θ)` is capped at `min(X, effect_limit)` and signed by
`effect_direction` (`positive` raises fitness, `negative` lowers it). The child's
fitness is `fitness * (1 + signed_effect)`. `effect_mean` and `effect_std` must be
positive, and `effect_limit` must lie in `(0, 1)` and be at least `effect_mean`;
otherwise the run is rejected at startup. Because the tail is clamped, the
realized mean is at or below `effect_mean` — larger `effect_std`/`effect_mean`
ratios make the downward bias stronger. The realized effect of every exported
mutation is written to the `Mutations` column and the snapshot payload, so
downstream classification uses the sampled sign, not `effect_direction`. With
`full_mutation_payload: false` those outputs contain driver mutations only;
passenger effects stay on the cells but are not exported. It defaults to `true`,
so every mutation is exported unless you switch it off.

The final positive/negative/neutral tallies compare each realized effect against
`mutation_effect_neutral_tolerance` (top-level config key, in `[0, 1)`), and
`|effect| <= tolerance` counts as neutral. The default is one `float` epsilon
(`≈1.19e-7`), the gap between `1.0` and the next representable `float`: effects at
that scale are at the resolution of the stored `fitness`, so their sign is
rounding noise rather than selection. This is a reporting threshold, not a claim
that fitness did not change. Raise it only when you want small effects treated as
drift on purpose, e.g. `"mutation_effect_neutral_tolerance": 0.001`; the band only
changes the reported counters, never the dynamics. See ADR-0012 ("Neutral band").

Run it with exports only:

```bash
./build/bin/CellEvoX --config quick_config.json --postprocess exports
```

Every run writes a timestamped directory below `output_path`; find the newest:

```bash
run_dir=$(ls -dt output/*/ | head -n 1)
```

Files worth opening, in order:

- `run_metadata.json` — `termination_reason`, `terminal_time` and
  `terminal_population`; this is the authoritative terminal state.
- `population_data/population_generation_<N>.bin` — snapshots written during the
  run; `exports` adds `<N>.csv` companions next to them. Columns and pitfalls
  are in [output-contract.md](output-contract.md#population-csv).
- `statistics/generational_statistics.csv` — fitness and mutation moments per
  sampled generation (`Generation` stores tau).
- `phylogeny/phylogenetic.gexf` and `phylogenetic_tree.csv` — the tree with
  `ALIVE`/`DEAD` `status`, written by `exports`.
- `config.json` — the effective configuration copied into the run directory.

Regenerate every plot and animation from that directory:

```bash
./build/bin/CellEvoX --analyze "$run_dir"
```

This writes `muller_plots/`, `general_plots/`, `mutation_histograms/`,
`vaf_diagrams/` and `visualizations/` inside the run directory. `--analyze` reads
CSV snapshots, and exports CSV companions from `.bin` files when no CSV exists.

## Tests

```bash
./build/bin/CellEvoXTests "~[benchmark]"
```

## Benchmarks

```bash
./build/bin/CellEvoXTests "[benchmark]"
python3 CellEvoX/tests/benchmarks/capture_baseline.py --binary build/bin/CellEvoXTests --out ci_baseline.json
python3 CellEvoX/tests/benchmarks/compare_benchmarks.py --binary build/bin/CellEvoXTests --baseline ci_baseline.json --threshold 0.05
```

Optional phase timing: build with `-DCELLEVOX_PROFILE_PHASES=ON` and set
`CELLEVOX_PROFILE_PHASES=<path-or-1>` at runtime.

## Web

Backend and frontend are separate long-running processes. Start each in its own
terminal from the repository root:

```bash
# terminal 1 — backend, starting in the repository root
cd web/backend && python3 -m venv .venv && .venv/bin/pip install -r requirements.txt
.venv/bin/uvicorn main:app --host 0.0.0.0 --port 7432 --reload

# terminal 2 — frontend, starting in the repository root
cd web/frontend && npm install && npm run dev
```

`web/start.sh` starts both on Unix-like systems, but it only invokes `npm run dev`
— install frontend dependencies once with `npm install` (or let the script's
first run fail and then install them). Backend port `7432`, frontend `5274`, and
the CORS allowlist is fixed. Point the backend at a specific binary with
`CELLEVOX_BINARY`. The backend runs one simulation job at a time and answers HTTP
409 otherwise. Its HTTP surface is `/api/config/schema`, `/api/simulation/*`,
`/api/results/*`, and the `/ws/logs` WebSocket; `web/backend/main.py` defines the
payloads.

## Batch runs

Save this as `batch_manifest.json` in the repository root. Each entry is either
`{"config": {...}}` (an inline config used verbatim) or `{"path": "..."}`, which
loads the whole referenced file. Sibling keys of `path` are ignored — including
`output_path` — so any overrides must live inside the referenced config. `path`
resolves against the manifest's directory (a manifest in `configs/` would need
`../quick_config.json`).

```json
{
  "runs": [
    {"path": "quick_config.json"},
    {
      "config": {
        "simulation_mode": "stochastic",
        "tau_step": 0.005,
        "initial_population": 200,
        "env_capacity": 200,
        "steps": 1000,
        "statistics_resolution": 1,
        "population_statistics_res": 1,
        "output_path": "./output",
        "mutations": [
          {"is_driver": true, "effect": 0.01, "probability": 0.0001, "id": 1}
        ]
      }
    }
  ]
}
```

```bash
python3 web/backend/run_batch.py --manifest batch_manifest.json \
  --parallel 2 --threads-per-run 5 --postprocess exports

# positional form: each argument is a config path
python3 web/backend/run_batch.py quick_config.json
```

Batches with more than one config are isolated automatically: the runner appends
`/<run_label>` (`<batch_id>_<NNN>`) to each config's `output_path`, and the engine
then creates its own timestamped directory below that. A config without
`output_path` defaults to `./output` in a batch and `./output_<run_label>` for a
single run. There is no per-entry `output_path` override.

For smoke tests use `quick_config.json` (10,000 steps). `example_config.json`
and `config.json` run about a million steps; `example_config.json` has a
placeholder output path.

`--threads-per-run` is forwarded as `--threads` and `CELLEVOX_TBB_THREADS`. Use
`exports` for headless batches; `full` adds plots and animations. Resolution
fields are in integer `T` units, not loop steps.

## CI notes

`.github/workflows/ci.yml` runs the test suite plus two performance gates in one
`bench-regression-check` job with a 10-minute ceiling.

The **deterministic instruction gate** blocks. `tests/benchmarks/perf_ir_gate.py`
runs six fixed-iteration workloads from `tests/perf_probe.cpp` under Valgrind
Callgrind and fails when retired instructions grow more than 2% (or above a
named `--accepted-delta`), when the two binaries print different checksums, or
when repeated runs of one side disagree. The probe is opt-in, so reproduce a
failure by building it in both trees:

```bash
cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release -DCELLEVOX_BUILD_PERF_PROBE=ON
cmake --build build --target CellEvoXPerfProbe -j"$(nproc)"
python3 CellEvoX/tests/benchmarks/perf_ir_gate.py \
  --base-binary <base-build>/bin/CellEvoXPerfProbe \
  --head-binary build/bin/CellEvoXPerfProbe
```

`--accepted-delta WORKLOAD=RATIO` is how a deliberately accepted cost is
recorded; do not raise `--threshold`. Rationale: ADR-0011.

The gate injects this PR's probe into the base checkout, so a red `Build Base`
with a green `Build Head` usually means the PR changed an interface the probe
uses (`SimulationEngine`, `CommonPopulationStep`, `PopulationSnapshotIO`,
`Cell`, `Run`, `MutationType`). Rebase or land that interface change first, or
update the probe: it is not a performance verdict. A failed build also means the
gate step is skipped, so no `perf-ir-gate.json` exists: a red build is the
evidence, and a missing verdict is not a pass.

The **paired wall-clock gate** (`ci_benchmark_gate.py --advisory-timing`) is
advisory: timings are reported, the 10% peak-RSS ceiling still blocks, and so
does a group that loses its RSS reading (lost coverage is not a pass). An
`UNKNOWN` reading, including a run that produced no groups at all, is a rerun,
not a verdict. The gate flips base/head order every round and judges a benchmark
on the median of the round means, so a single noisy round widens the interval
instead of moving the result. CI invokes it as:

```bash
python3 CellEvoX/tests/benchmarks/ci_benchmark_gate.py \
  --base-binary <base-build>/bin/CellEvoXTests \
  --head-binary <head-build>/bin/CellEvoXTests \
  --groups quick --rounds 3 --initial-samples 3 \
  --threshold 0.05 --memory-threshold 0.10 --max-relative-ci 0.05 \
  --advisory-timing \
  --benchmark-warmup-time 200 --benchmark-resamples 20000 \
  --benchmark-confidence-interval 0.95 \
  --out-dir benchmark_reports --report-json benchmark_reports/perf-gate.json
```

Use the same flags locally, or the sample count will not match CI. `--retry-samples`
defaults to 12 and only applies to a non-advisory run whose timings come back
`NOISY CI` or `UNSTABLE CI`. Advisory mode never retries and ignores the flag even
when it is set: a retry re-runs the whole group (every round, both binaries),
which does not fit the 10-minute ceiling for a signal that cannot block. A wide
advisory interval is therefore answered by rerunning the job. Rationale:
ADR-0011.

The 10-minute ceiling was measured with a warm ccache. A cold-cache run can time
out; a timeout is job-level, so it skips both gates and the report upload. Rerun
the job, and never read a missing verdict as a pass.

The base build's `-DSKIP_GUI=ON` flag is a dead leftover from an older baseline;
do not treat it as a requirement.

`.github/workflows/ai-review.yml` runs the advisory AI review
(`tools/ai_review.py`, DeepSeek via OpenRouter) on non-draft pull
requests from this repository and rewrites one sticky PR comment on every push.
It needs the repository secret `OPENROUTER_API_KEY`; fork PRs are skipped
because secrets are not exposed to them. The job fails only when the review
cannot run (missing key, API error, unparseable response) — findings never block
the merge. Run it locally against the same diff:

```bash
OPENROUTER_API_KEY=... python3 tools/ai_review.py \
  --range origin/main...HEAD --reasoning off
```

`--dry-run` builds the payload and writes it under
`/tmp/aireview/out/<slug>.payload.txt` without a model call, which is the way to
check what would leave the repository (`--out` moves that directory). The
tool's tests run in CI (`review-tools` job) and never touch the network.

`.github/workflows/robin.yml` runs the third-party Robin action on the same
events, the same model and the same `OPENROUTER_API_KEY`, as an advisory
comparison arm: it posts its own comment next to ours and is not a merge gate.
It is pinned to the `v2.13.3` commit, runs single-shot (`agent-mode: "off"`) and
must never submit `REQUEST_CHANGES` (`request-changes: "false"`). If Robin is
retired, delete that file; nothing else depends on it. Rationale: ADR-0010.

`.github/workflows/resolve-review-threads.yml` automates the `Fixed in <sha>`
(and `Addressed in <sha>`) bookkeeping contract from `AGENTS.md` for
bot-authored threads on non-draft, same-repository pull requests. It triggers
on `pull_request` (`synchronize`, `ready_for_review`) and
`pull_request_review_comment` (`created`, `edited`), never checks out PR code,
and requires `contents: write` plus `pull-requests: write` on its single job
because GitHub gates GraphQL `resolveReviewThread` behind `contents: write`. It
fails closed on PRs above GitHub's 250-commit API cap, merge commits, commits
hitting the 3000-file REST cap when the flagged path is absent from the
returned files (logged as truncated rather than as an untouched file),
ambiguous SHAs, later `Deferred` / `Not applicable` markers, mid-run PR head or
disposition changes, and threads reopened by hand after an earlier automated
close for the same commit (tracked via the sticky audit comment; re-closing
such a thread for the same SHA requires manual resolution). The test suite
extracts and executes the inline workflow script in Node against mocked GitHub
REST/GraphQL APIs (requires Python 3 and Node, no network) and runs in CI's
`review-tools` job:

```bash
python3 -m pytest -q tools/test_resolve_review_threads.py
# or stdlib-only without pytest:
python3 -m unittest -v tools/test_resolve_review_threads.py
```
