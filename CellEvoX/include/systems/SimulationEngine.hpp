#pragma once
#include <tbb/concurrent_hash_map.h>
#include <tbb/concurrent_vector.h>

#include <atomic>
#include <csignal>
#include <fstream>
#include <limits>
#include <map>
#include <utility>
#include <vector>

#include "ecs/Cell.hpp"
#include "ecs/Run.hpp"
#include "systems/DensePopulation.hpp"

using CellMap = tbb::concurrent_hash_map<uint32_t, Cell>;
using Graveyard = tbb::concurrent_hash_map<uint32_t, std::pair<uint32_t, double>>;
enum class SimulationType {
  STOCHASTIC_TAU_LEAP,
  SPATIAL_3D_CAPACITY
};

struct SimulationConfig {
  SimulationType sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
  double tau_step = 0.005;
  uint32_t seed = 42;
  size_t initial_population = 0;
  size_t env_capacity = 0;
  size_t steps = 0;
  uint32_t stat_res = 1;
  uint32_t popul_res = 1;
  int graveyard_pruning_interval = 0;
  size_t max_population_cutoff = 0;  // 0 = disabled; stop when N >= this value
  std::string output_path;
  std::vector<MutationType> mutations;
  bool full_mutation_payload = true;
  int verbosity = 2; // 0: off, 1: minimal, 2: full
  uint32_t phylogeny_num_cells_sampling = 100;
  float spatial_domain_size = 200.0f;
  float spring_constant = 0.5f;
  float mech_dt = 0.1f;
  int mech_substeps = 5;
  float epsilon = 0.1f;
  // A realized mutation effect with |effect| at or below this band is reported
  // as neutral. One float epsilon (~1.19e-7) is the gap between 1.0 and the next
  // representable float, the resolution of `Cell::fitness`. This is a reporting
  // threshold, not proof that fitness did not change. Raise it to treat small
  // effects as drift on purpose (see ADR-0012, "Neutral band").
  double mutation_effect_neutral_tolerance = std::numeric_limits<float>::epsilon();
};

// Mutation probabilities are stored as `float`, so rounding the inputs can make
// a pool that is exactly 1 in decimal sum to slightly more: 0.2f + 0.8f ==
// 1.0000000149. Each input is off by at most half a float ulp, so the total
// overshoot of an exact-1 pool is bounded by half an ulp at 1.0 (~5.96e-8).
// One full ulp (`float` epsilon, 2^-23) accepts that rounding while still
// rejecting a pool that is genuinely over-full: 1 + 5e-6 is ~42 ulps above 1
// and would let the first mutation claim the whole nominal draw range. The
// config validator, the runtime guard in CommonPopulationStep and the HTTP API
// share this value so every layer accepts and rejects the same configs.
inline constexpr double kTotalMutationProbabilityTolerance =
    static_cast<double>(std::numeric_limits<float>::epsilon());

struct StatSnapshot {
  double tau;
  double mean_fitness;
  double fitness_variance;
  double mean_mutations;
  double mutations_variance;
  size_t total_living_cells;
  double fitness_third_central_moment;
  double fitness_fourth_central_moment;
  double mutations_third_central_moment;
  double mutations_fourth_central_moment;
};

class SimulationEngine {
 public:
  SimulationEngine(std::shared_ptr<SimulationConfig>);

  static std::atomic<bool> shutdown_requested;
  static void signalHandler(int signum);

  void step();
  ecs::Run run(uint32_t steps);
  void stop();

 private:
  void runSteps(uint32_t steps);
  void stochasticStep();
  void pruneGraveyard();
  void takeStatSnapshot();
  void takePopulationSnapshot();
  CellEvoX::systems::DensePopulation population;
  // <id, <parent_id, death_time>>
  Graveyard cells_graveyard;
  std::map<uint8_t, MutationType> available_mutation_types;
  std::vector<StatSnapshot> generational_stat_report;
  std::vector<std::pair<int, CellMap>> generational_popul_report;
  size_t actual_population;
  size_t total_deaths;
  double tau;
  double total_mutation_probability;
  double total_mutation_rate;
  int last_stat_snapshot_tau = 0;
  int last_population_snapshot_tau = 0;
  int last_memory_log_tau = 0;
  int last_pruning_tau = -1;
  ecs::TerminationReason termination_reason = ecs::TerminationReason::PlannedHorizon;
  std::shared_ptr<SimulationConfig> config;
  
  std::ofstream memory_log_file;
  void logMemoryUsage();
  size_t getRSS();
};
