# Reference run

This two-generation stochastic run exercises driver and passenger mutations.
Run it from the repository root with `CellEvoX` on your `PATH`. For a local
build, add `$PWD/build/bin` to your `PATH`.

```bash
CellEvoX --config examples/reference_run/config.json --postprocess exports
```

The timestamped directory name under `output/` varies with each run. Set
`run_dir` to the directory printed by CellEvoX and compare the four exports
with [expected/](expected/). Sort the phylogeny and population files for the
comparison because their rows are identified by node and cell IDs.

```bash
run_dir='output/<run_timestamp>' # replace with the actual directory
expected=examples/reference_run/expected

diff -u "$expected/run_metadata.json" "$run_dir/run_metadata.json"
diff -u "$expected/statistics/generational_statistics.csv" \
  "$run_dir/statistics/generational_statistics.csv"
for file in phylogeny/phylogenetic_tree.csv population_data/population_generation_2.csv; do
  diff -u <(sort "$expected/$file") <(sort "$run_dir/$file")
done
```

The run reaches the planned horizon with 47 living cells, including 27 with
mutations. At generation 2, `MeanMutations` is approximately 0.659574.

The seed and configuration reproduce event draws across thread counts.
Floating-point output can vary across builds and hosts due to compiler flags,
the math library, and reduction order, so bit-identical files across machines
are not guaranteed. Portable builds (`-DCELLEVOX_NATIVE_OPTIMIZATIONS=OFF`)
are preferred for cross-host comparisons. The regression test compares
floating-point fields with a tolerance and checks IDs, counts, mutation
payloads, and headers exactly. See [ADR-0001](../../docs/adr/0001-determinism.md).
