[![Docker](https://github.com/dxrgrabowski/CellEvoX/actions/workflows/docker-publish.yml/badge.svg)](https://github.com/dxrgrabowski/CellEvoX/actions/workflows/docker-publish.yml)
# CellEvoX

CellEvoX is a stochastic clonal-population simulator for studying mutation,
selection, and lineage dynamics under a soft carrying capacity. It produces
reproducible population statistics, phylogenies, Muller plots, and 2D/3D
visualizations, and ships with a local React/FastAPI control surface.

Two simulation modes are supported: **non-spatial stochastic tau-leap** and
**3D spatial capacity** (the stochastic model plus an xyz mechanical overlay). Both use the
same dense population step. The base model has no X/Y coordinates; "2D" refers
to its visualizations.

## Documentation

- [AGENTS.md](AGENTS.md) — domain invariants, guardrails, and known tech debt.
- [docs/runbook.md](docs/runbook.md) — build, test, benchmark, and run commands.
- [docs/output-contract.md](docs/output-contract.md) — run outputs and snapshot ABI.
- [docs/adr/](docs/adr/README.md) — why the system is built this way.

## Visualization

### 3D Tumor Growth
![Tumor Growth 3D](assets/tumor_growth_3d.gif)

### 2D Clone Growth
![Clone Growth 2D](assets/clone_growth_2d.gif)

Both are written under `visualizations/` inside the run directory.

## Quick start

Use the [reference example](examples/reference_run/) to verify your installation
against checked-in outputs.

```bash
cmake -B build -S CellEvoX -DCMAKE_BUILD_TYPE=Release
cmake --build build --target CellEvoX CellEvoXTests -j
./build/bin/CellEvoXTests "~[benchmark]"
./build/bin/CellEvoX --config quick_config.json
./build/bin/CellEvoX --analyze output/<run_dir>
```

### Quick start with Docker

The published image includes a Release build with
`-DCELLEVOX_NATIVE_OPTIMIZATIONS=OFF` and the Python visualization dependencies.
Run the example from the repository root.

```bash
mkdir -p output-docker
cp quick_config.json output-docker/
docker run --rm --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD/output-docker,target=/work" --workdir /work \
  ghcr.io/dxrgrabowski/cellevox:main \
  CellEvoX --config quick_config.json --postprocess exports
```

Find the results under `output-docker/output/`. See the
[runbook](docs/runbook.md#run-with-docker) for Docker and native build instructions.

## Credits

- **Author / Lead Developer:** Dawid Grabowski
  ([ORCID](https://orcid.org/0009-0005-9502-3057),
  [LinkedIn](https://www.linkedin.com/in/dawidgraabowski))
- **Supervision / Initial concept:** Wojciech Łabaj
  ([ORCID](https://orcid.org/0000-0002-9589-2341),
  [GitHub](https://github.com/WojciechLabaj))

## Contact

Dawid Grabowski — dxrsoftware@gmail.com
