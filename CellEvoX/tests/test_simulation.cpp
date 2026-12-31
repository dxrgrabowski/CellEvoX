#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <map>
#include <numeric>
#include <random>
#include <cmath>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tbb/global_control.h>
#include "core/RunDataEngine.hpp"
#include "io/PopulationSnapshotIO.hpp"
#include "utils/DeterministicRng.hpp"
#include "utils/SimulationConfig.hpp"
#include "spatial/SpatialHashGrid.hpp"
#include "systems/CommonPopulationStep.hpp"
#include "systems/SimulationEngine.hpp"
#include "systems/SimulationEngine3DCapacity.hpp"
#include "ecs/Cell.hpp"

// Namespace using removed

namespace {

std::filesystem::path testTempPath(std::string_view name) {
    return std::filesystem::temp_directory_path() / "cellevox_tests" / name;
}

std::string testTempString(std::string_view name) {
    return testTempPath(name).string();
}

MutationType gammaMutation(uint8_t type_id, float probability, bool is_driver,
                           MutationEffectDirection direction) {
    MutationType mutation{};
    mutation.probability = probability;
    mutation.type_id = type_id;
    mutation.is_driver = is_driver;
    mutation.effect_mode = MutationEffectMode::Gamma;
    mutation.effect_mean = 0.05f;
    mutation.effect_std = 0.02f;
    mutation.effect_direction = direction;
    mutation.effect_limit = 0.2f;
    return mutation;
}

MutationType poissonMutation(uint8_t type_id) {
    MutationType mutation{};
    mutation.type_id = type_id;
    mutation.is_driver = true;
    mutation.effect = 0.01f;
    mutation.count_model = MutationCountModel::Poisson;
    mutation.lambda = 2.5f;
    return mutation;
}

}  // namespace

inline std::vector<CellEvoX::io::PopulationSnapshotRecord> read_population_snapshot(
    const std::filesystem::path& path
);

TEST_CASE("SimulationConfig parses correctly from default JSON", "[SimulationConfig]") {
    nlohmann::json j = {
        {"stochastic", true},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array({
            {{"effect", 0.0}, {"probability", 0.1}, {"id", 1}, {"is_driver", false}},
            {{"effect", 0.1}, {"probability", 0.01}, {"id", 2}, {"is_driver", true}}
        })}
    };

    auto config = utils::fromJson(j);

    REQUIRE(config.sim_type == SimulationType::STOCHASTIC_TAU_LEAP);
    REQUIRE(config.tau_step == 0.005);
    REQUIRE(config.initial_population == 100);
    REQUIRE(config.env_capacity == 1000);
    REQUIRE(config.steps == 20);
    REQUIRE(config.stat_res == 1);
    REQUIRE(config.popul_res == 5);
    REQUIRE(config.output_path == "./output/");
    REQUIRE(config.full_mutation_payload);
    REQUIRE(config.mutations.size() == 2);
    REQUIRE(config.mutations[1].is_driver == true);
    // A missing effect_mode keeps the constant fitness effect.
    REQUIRE(config.mutations[0].effect_mode == MutationEffectMode::Constant);
    REQUIRE(config.mutations[1].effect == Catch::Approx(0.1f));
}

TEST_CASE("SimulationConfig rejects unsafe values", "[SimulationConfig][Correctness]") {
    nlohmann::json j = {
        {"simulation_mode", "stochastic"},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array({
            {{"effect", 0.0}, {"probability", 0.1}, {"id", 1}, {"is_driver", false}}
        })}
    };

    auto invalid = j;
    invalid["statistics_resolution"] = 0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = j;
    invalid["population_statistics_res"] = 0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = j;
    invalid["mutations"][0]["probability"] = 1.5;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = j;
    invalid["mutations"][0]["effect"] = -1.0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);
}

namespace {

nlohmann::json gammaMutationConfig() {
    return {
        {"simulation_mode", "stochastic"},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array({
            {{"effect", 0.0}, {"probability", 0.1}, {"id", 1}, {"is_driver", false},
             {"effect_mode", "gamma"}, {"effect_mean", 0.05}, {"effect_std", 0.02},
             {"effect_direction", "negative"}, {"effect_limit", 0.2}}
        })}
    };
}

}  // namespace

TEST_CASE("SimulationConfig rejects unknown JSON keys", "[SimulationConfig][Correctness]") {
    using Catch::Matchers::ContainsSubstring;
    using Catch::Matchers::MessageMatches;

    auto invalid = gammaMutationConfig();
    SECTION("Unexpected top-level key") {
        invalid["tau_steps"] = 0.005;
        REQUIRE_THROWS_MATCHES(utils::fromJson(invalid), std::runtime_error,
                               MessageMatches(ContainsSubstring("unknown key 'tau_steps'")));
    }
    SECTION("Removed log_level key") {
        invalid["log_level"] = "debug";
        REQUIRE_THROWS_MATCHES(utils::fromJson(invalid), std::runtime_error,
                               MessageMatches(ContainsSubstring("unknown key 'log_level'")));
    }
    SECTION("Unexpected mutation key") {
        invalid["mutations"][0]["effct"] = 0.1;
        REQUIRE_THROWS_MATCHES(utils::fromJson(invalid), std::runtime_error,
                               MessageMatches(ContainsSubstring("unknown key 'effct'")));
    }
}

TEST_CASE("SimulationConfig rejects invalid JSON shapes", "[SimulationConfig][Correctness]") {
    using Catch::Matchers::ContainsSubstring;
    using Catch::Matchers::MessageMatches;

    SECTION("Root is not an object") {
        REQUIRE_THROWS_MATCHES(utils::fromJson(nlohmann::json::array()), std::runtime_error,
                               MessageMatches(ContainsSubstring("root must be an object")));
    }
    SECTION("Mutations is not an array") {
        auto invalid = gammaMutationConfig();
        invalid["mutations"] = nlohmann::json::object();
        REQUIRE_THROWS_MATCHES(utils::fromJson(invalid), std::runtime_error,
                               MessageMatches(ContainsSubstring("mutations must be an array")));
    }
    SECTION("Mutation entry is not an object") {
        auto invalid = gammaMutationConfig();
        invalid["mutations"].push_back(nullptr);
        REQUIRE_THROWS_MATCHES(utils::fromJson(invalid), std::runtime_error,
                               MessageMatches(ContainsSubstring("mutations[1] must be an object")));
    }
}

TEST_CASE("SimulationConfig parses checked-in configs", "[SimulationConfig]") {
    const auto filename = GENERATE("quick_config.json", "config.json",
                                   "example_config.json", "test_config.json");
    const auto path = std::filesystem::path(CELLEVOX_SOURCE_DIR).parent_path() / filename;
    CAPTURE(path.string());
    std::ifstream input(path);
    REQUIRE(input.is_open());
    REQUIRE_NOTHROW(utils::fromJson(nlohmann::json::parse(input)));
}

TEST_CASE("SimulationConfig parses gamma mutation effects", "[SimulationConfig][Gamma]") {
    auto config = utils::fromJson(gammaMutationConfig());

    REQUIRE(config.mutations.size() == 1);
    const auto& mutation = config.mutations[0];
    REQUIRE(mutation.effect_mode == MutationEffectMode::Gamma);
    REQUIRE(mutation.effect_mean == Catch::Approx(0.05f));
    REQUIRE(mutation.effect_std == Catch::Approx(0.02f));
    REQUIRE(mutation.effect_limit == Catch::Approx(0.2f));
    REQUIRE(mutation.effect_direction == MutationEffectDirection::Negative);
    REQUIRE(mutation.directionSign() == Catch::Approx(-1.0));
    REQUIRE(mutation.gammaShape() == Catch::Approx(6.25));
    REQUIRE(mutation.gammaScale() == Catch::Approx(0.008));

    auto positive = gammaMutationConfig();
    positive["mutations"][0]["effect_direction"] = "positive";
    REQUIRE(utils::fromJson(positive).mutations[0].directionSign() == Catch::Approx(1.0));
}

TEST_CASE("SimulationConfig accepts fields retained when switching mutation effect modes",
          "[SimulationConfig][Gamma]") {
    auto json = gammaMutationConfig();
    json["mutations"][0]["effect"] = 0.1;
    REQUIRE(utils::fromJson(json).mutations[0].effect_mode == MutationEffectMode::Gamma);

    json["mutations"][0]["effect_mode"] = "constant";
    const auto config = utils::fromJson(json);
    REQUIRE(config.mutations[0].effect_mode == MutationEffectMode::Constant);
    REQUIRE(config.mutations[0].effect == Catch::Approx(0.1f));
}

TEST_CASE("SimulationConfig rejects invalid gamma mutation effects",
          "[SimulationConfig][Gamma][Correctness]") {
    auto invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_mean"] = 0.0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_mean"] = -0.05;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_std"] = 0.0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_limit"] = 0.0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_limit"] = 1.0;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    // The cap must not sit below the requested mean.
    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_limit"] = 0.04;
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_direction"] = "up";
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);

    invalid = gammaMutationConfig();
    invalid["mutations"][0]["effect_mode"] = "lognormal";
    REQUIRE_THROWS_AS(utils::fromJson(invalid), std::runtime_error);
}

namespace {

nlohmann::json mutationCountModelConfig() {
    return {
        {"simulation_mode", "stochastic"},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array({
            {{"effect", 0.0}, {"probability", 0.1}, {"id", 1}, {"is_driver", false}}
        })}
    };
}

}  // namespace

TEST_CASE("SimulationConfig parses hybrid mutation count models",
          "[SimulationConfig][MutationCount]") {
    auto config = utils::fromJson(mutationCountModelConfig());
    REQUIRE(config.mutations.size() == 1);
    // A missing count_model keeps the legacy Bernoulli behaviour.
    REQUIRE(config.mutations[0].count_model == MutationCountModel::Bernoulli);
    REQUIRE(config.mutations[0].probability == Catch::Approx(0.1f));
    REQUIRE(config.mutations[0].lambda == Catch::Approx(0.0f));

    auto hybrid = mutationCountModelConfig();
    hybrid["mutations"] = nlohmann::json::array({
        {{"effect", 0.0}, {"probability", 0.2}, {"id", 1}, {"is_driver", false}},
        {{"effect", 0.05}, {"count_model", "poisson"}, {"lambda", 2.5}, {"id", 2},
         {"is_driver", true}},
    });
    config = utils::fromJson(hybrid);
    REQUIRE(config.mutations.size() == 2);
    REQUIRE(config.mutations[0].count_model == MutationCountModel::Bernoulli);
    REQUIRE(config.mutations[1].count_model == MutationCountModel::Poisson);
    REQUIRE(config.mutations[1].lambda == Catch::Approx(2.5f));
    REQUIRE(config.mutations[1].probability == Catch::Approx(0.0f));

    // An explicit count_model is accepted for the legacy model too.
    auto explicit_bernoulli = mutationCountModelConfig();
    explicit_bernoulli["mutations"][0]["count_model"] = "bernoulli";
    REQUIRE(utils::fromJson(explicit_bernoulli).mutations[0].count_model ==
            MutationCountModel::Bernoulli);
}

TEST_CASE("SimulationConfig rejects invalid mutation count models",
          "[SimulationConfig][MutationCount][Correctness]") {
    auto invalid = mutationCountModelConfig();
    invalid["mutations"][0].erase("probability");
    invalid["mutations"][0]["count_model"] = "poisson";
    REQUIRE_THROWS(utils::fromJson(invalid));

    invalid = mutationCountModelConfig();
    invalid["mutations"][0]["count_model"] = "poisson";
    invalid["mutations"][0]["lambda"] = 1.0;
    REQUIRE_THROWS_WITH(
        utils::fromJson(invalid),
        Catch::Matchers::ContainsSubstring("poisson") &&
            Catch::Matchers::ContainsSubstring("probability"));

    invalid = mutationCountModelConfig();
    invalid["mutations"][0]["lambda"] = 1.0;
    REQUIRE_THROWS_WITH(
        utils::fromJson(invalid),
        Catch::Matchers::ContainsSubstring("bernoulli") &&
            Catch::Matchers::ContainsSubstring("lambda"));

    invalid = mutationCountModelConfig();
    invalid["mutations"][0]["count_model"] = "binomial";
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("count_model"));

    invalid = mutationCountModelConfig();
    invalid["mutations"][0].erase("probability");
    invalid["mutations"][0]["count_model"] = "poisson";
    invalid["mutations"][0]["lambda"] = -0.5;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("lambda"));

    // A tiny negative double becomes -0.0f in the float cast, so the sign must
    // be checked before conversion; otherwise the CLI accepts a rate the API
    // rejects.
    invalid = mutationCountModelConfig();
    invalid["mutations"][0].erase("probability");
    invalid["mutations"][0]["count_model"] = "poisson";
    invalid["mutations"][0]["lambda"] = -1e-50;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("lambda"));

    // A finite double above the range must be rejected before the float cast
    // turns it into infinity.
    invalid["mutations"][0]["lambda"] = 1e39;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("lambda"));

    // Bernoulli probabilities share one pool and must not exceed one.
    invalid = mutationCountModelConfig();
    invalid["mutations"] = nlohmann::json::array({
        {{"effect", 0.0}, {"probability", 0.7}, {"id", 1}, {"is_driver", false}},
        {{"effect", 0.0}, {"probability", 0.7}, {"id", 2}, {"is_driver", false}},
    });
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("probability"));

    // slot is a uint16, so a single rate above 65536 cannot be stored.
    invalid = mutationCountModelConfig();
    invalid["mutations"][0].erase("probability");
    invalid["mutations"][0]["count_model"] = "poisson";
    invalid["mutations"][0]["lambda"] = 70000.0;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("lambda"));

    // A division draws one count at the summed rate, so Lambda is capped too.
    invalid = mutationCountModelConfig();
    invalid["mutations"] = nlohmann::json::array({
        {{"effect", 0.0}, {"count_model", "poisson"}, {"lambda", 40000.0}, {"id", 1},
         {"is_driver", false}},
        {{"effect", 0.0}, {"count_model", "poisson"}, {"lambda", 40000.0}, {"id", 2},
         {"is_driver", false}},
    });
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("lambda"));

    // count_model must be a string; a non-string must not surface as a raw
    // nlohmann type_error.
    invalid = mutationCountModelConfig();
    invalid["mutations"][0]["count_model"] = 1;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("count_model"));

    invalid = mutationCountModelConfig();
    invalid["mutations"][0]["effect_mode"] = 1;
    REQUIRE_THROWS_WITH(utils::fromJson(invalid),
                        Catch::Matchers::ContainsSubstring("effect_mode"));
}

TEST_CASE("SimulationConfig tolerates float32 rounding in the Bernoulli pool",
          "[SimulationConfig][MutationCount][Correctness]") {
    // The probabilities are stored as float, so 0.2f + 0.8f sums to
    // 1.0000000149 in double. A pool that is exactly 1 in decimal must still be
    // accepted, matching the HTTP validator.
    auto config = mutationCountModelConfig();
    config["mutations"] = nlohmann::json::array({
        {{"effect", 0.0}, {"probability", 0.2}, {"id", 1}, {"is_driver", false}},
        {{"effect", 0.0}, {"probability", 0.8}, {"id", 2}, {"is_driver", false}},
    });
    REQUIRE_NOTHROW(utils::fromJson(config));

    // A genuinely over-full pool stays rejected.
    config["mutations"][1]["probability"] = 0.9;
    REQUIRE_THROWS_WITH(utils::fromJson(config),
                        Catch::Matchers::ContainsSubstring("probability"));

    // The tolerance covers float rounding only, not a real overshoot: 5e-6 is
    // ~42 float ulps above 1 and would let the first mutation claim the whole
    // nominal draw range.
    config["mutations"] = nlohmann::json::array({
        {{"effect", 0.0}, {"probability", 1.0}, {"id", 1}, {"is_driver", false}},
        {{"effect", 0.0}, {"probability", 5e-6}, {"id", 2}, {"is_driver", false}},
    });
    REQUIRE_THROWS_WITH(utils::fromJson(config),
                        Catch::Matchers::ContainsSubstring("probability"));
}

TEST_CASE("SimulationConfig rejects the removed deterministic RK4 mode",
          "[SimulationConfig][Correctness]") {
    nlohmann::json j = {
        {"simulation_mode", "deterministic"},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array()}
    };

    REQUIRE_THROWS_WITH(
        utils::fromJson(j),
        Catch::Matchers::ContainsSubstring("deterministic") &&
            Catch::Matchers::ContainsSubstring(
                "Supported modes: stochastic, spatial_3d_capacity"));
}

TEST_CASE("SimulationConfig rejects legacy stochastic: false",
          "[SimulationConfig][Correctness]") {
    nlohmann::json j = {
        {"stochastic", false},
        {"tau_step", 0.005},
        {"initial_population", 100},
        {"env_capacity", 1000},
        {"steps", 20},
        {"statistics_resolution", 1},
        {"population_statistics_res", 5},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array()}
    };

    REQUIRE_THROWS_WITH(
        utils::fromJson(j),
        Catch::Matchers::ContainsSubstring("stochastic: false") &&
            Catch::Matchers::ContainsSubstring(
                "Supported modes: stochastic, spatial_3d_capacity"));
}

TEST_CASE("SimulationConfig rejects legacy stochastic: false with a simulation_mode",
          "[SimulationConfig][Correctness]") {
    for (const char* mode : {"stochastic", "spatial_3d_capacity"}) {
        nlohmann::json j = {
            {"simulation_mode", mode},
            {"stochastic", false},
            {"tau_step", 0.005},
            {"initial_population", 100},
            {"env_capacity", 1000},
            {"steps", 20},
            {"statistics_resolution", 1},
            {"population_statistics_res", 5},
            {"output_path", "./output/"},
            {"mutations", nlohmann::json::array()}
        };

        REQUIRE_THROWS_WITH(
            utils::fromJson(j),
            Catch::Matchers::ContainsSubstring("stochastic: false") &&
                Catch::Matchers::ContainsSubstring(
                    "Supported modes: stochastic, spatial_3d_capacity"));
    }
}

TEST_CASE("SimulationConfig rejects removed spatial 3D density mode",
          "[SimulationConfig][Spatial3D]") {
    nlohmann::json j = {
        {"stochastic", true},
        {"simulation_mode", "spatial_3d_density"},
        {"tau_step", 0.05},
        {"initial_population", 32},
        {"env_capacity", 1000},
        {"steps", 10},
        {"statistics_resolution", 1},
        {"population_statistics_res", 2},
        {"output_path", "./output/"},
        {"mutations", nlohmann::json::array()}
    };

    REQUIRE_THROWS_AS(utils::fromJson(j), std::runtime_error);
}

TEST_CASE("SimulationConfig parses spatial 3D capacity mode", "[SimulationConfig][Spatial3DCapacity]") {
    nlohmann::json j = {
        {"stochastic", true},
        {"simulation_mode", "spatial_3d_capacity"},
        {"tau_step", 0.05},
        {"initial_population", 32},
        {"env_capacity", 1000},
        {"steps", 10},
        {"statistics_resolution", 1},
        {"population_statistics_res", 2},
        {"output_path", "./output/"},
        {"full_mutation_payload", true},
        {"spatial_domain_size", 256.0},
        {"mutations", nlohmann::json::array()}
    };

    auto config = utils::fromJson(j);

    REQUIRE(config.sim_type == SimulationType::SPATIAL_3D_CAPACITY);
    REQUIRE(config.env_capacity == 1000);
    REQUIRE(config.spatial_domain_size == Catch::Approx(256.0));
    REQUIRE(config.full_mutation_payload);
}

TEST_CASE("SpatialHashGrid returns neighbors from nearby voxels", "[SpatialHashGrid]") {
    SpatialHashGrid grid(2.0f, 20.0f);
    std::vector<uint32_t> ids = {10, 11, 12};
    std::vector<float> px = {1.0f, 2.2f, 10.0f};
    std::vector<float> py = {1.0f, 1.1f, 10.0f};
    std::vector<float> pz = {1.0f, 0.9f, 10.0f};

    grid.rebuild(ids, px, py, pz);

    std::vector<uint32_t> neighbors;
    grid.queryRadius(1.0f, 1.0f, 1.0f, 2.0f, [&](uint32_t id) {
        neighbors.push_back(id);
    });

    std::sort(neighbors.begin(), neighbors.end());
    REQUIRE(neighbors == std::vector<uint32_t>{10, 11});
}

TEST_CASE("SpatialHashGrid handles large rebuilds through the parallel sort path", "[SpatialHashGrid][Parallel]") {
    constexpr uint32_t cell_count = 4096;
    SpatialHashGrid grid(2.0f, 64.0f);
    std::vector<uint32_t> ids;
    std::vector<float> px;
    std::vector<float> py;
    std::vector<float> pz;
    ids.reserve(cell_count);
    px.reserve(cell_count);
    py.reserve(cell_count);
    pz.reserve(cell_count);

    for (uint32_t i = 0; i < cell_count; ++i) {
        const uint32_t id = cell_count - i;
        ids.push_back(id);
        px.push_back(static_cast<float>((i * 17) % 63));
        py.push_back(static_cast<float>((i * 31) % 63));
        pz.push_back(static_cast<float>((i * 47) % 63));
    }

    grid.rebuild(ids, px, py, pz);

    std::vector<uint32_t> neighbors;
    grid.queryRadius(32.0f, 32.0f, 32.0f, 128.0f, [&](uint32_t id) {
        neighbors.push_back(id);
    });

    std::sort(neighbors.begin(), neighbors.end());
    std::vector<uint32_t> expected(cell_count);
    std::iota(expected.begin(), expected.end(), 1u);
    REQUIRE(neighbors == expected);
}

TEST_CASE("Cell Initialization and Inheritance", "[Cell]") {
    Cell parent(1);
    parent.fitness = 1.0;
    parent.mutations.push_back({0, 1, 0, 0.0f}); // Parent has a mutation

    Cell child(parent, 1.25); // Create child from parent with higher fitness
    
    REQUIRE(child.parent_id == 1);
    REQUIRE(child.fitness == 1.25);
    REQUIRE(child.mutations.size() == 1);
    REQUIRE(child.mutations[0].mutation_type == 1); // Child inherits mutation type
    REQUIRE(child.id == 0); // ID hasn't been explicitly assigned yet
}

TEST_CASE("CommonPopulationStep preserves deterministic event payloads", "[CommonPopulationStep][Determinism][Correctness]") {
    SimulationConfig config;
    config.tau_step = 1.0;
    config.env_capacity = 1000000000;

    CellEvoX::systems::DensePopulation population(3);
    auto insert_cell = [&](uint32_t id, uint32_t parent_id) {
        auto& cell = population.at(id);
        cell.parent_id = parent_id;
        cell.fitness = 1.0e20f;
    };

    insert_cell(2, 102);
    insert_cell(0, 100);
    insert_cell(1, 101);

    Graveyard graveyard;
    const std::map<uint8_t, MutationType> mutations = {
        {7, MutationType{0.0f, 1.0f, 7, true}},
    };
    size_t actual_population = 3;
    size_t total_deaths = 0;

    const auto result = CellEvoX::systems::applyCommonPopulationStep(population,
                                                                     config,
                                                                     mutations,
                                                                     1.0,
                                                                     0.0,
                                                                     actual_population,
                                                                     total_deaths,
                                                                     12.5);

    CellMap cells;
    population.materializeCells(cells, actual_population);
    population.materializeGraveyard(graveyard);

    REQUIRE(actual_population == 6);
    REQUIRE(total_deaths == 3);
    REQUIRE(cells.size() == 6);
    REQUIRE(graveyard.size() == 3);

    std::vector<std::pair<uint32_t, uint32_t>> births;
    for (const auto& birth : result.births) {
        births.push_back({birth.id, birth.parent_id});
    }
    REQUIRE(births == std::vector<std::pair<uint32_t, uint32_t>>{
                          {3, 0}, {4, 0}, {5, 1}, {6, 1}, {7, 2}, {8, 2}});

    std::vector<std::pair<uint32_t, uint32_t>> deaths;
    for (const auto& death : result.deaths) {
        deaths.push_back({death.id, death.parent_id});
    }
    REQUIRE(deaths == std::vector<std::pair<uint32_t, uint32_t>>{{0, 100}, {1, 101}, {2, 102}});

    for (const auto& [dead_id, parent_id] : deaths) {
        CellMap::const_accessor dead_cell;
        REQUIRE_FALSE(cells.find(dead_cell, dead_id));

        Graveyard::const_accessor graveyard_entry;
        REQUIRE(graveyard.find(graveyard_entry, dead_id));
        REQUIRE(graveyard_entry->second.first == parent_id);
        REQUIRE(graveyard_entry->second.second == Catch::Approx(12.5));
    }

    auto require_daughter = [&](uint32_t id, uint32_t parent_id, bool mutated) {
        CellMap::const_accessor accessor;
        REQUIRE(cells.find(accessor, id));
        REQUIRE(accessor->second.id == id);
        REQUIRE(accessor->second.parent_id == parent_id);
        REQUIRE(accessor->second.fitness == Catch::Approx(1.0e20f));
        if (mutated) {
            REQUIRE(accessor->second.mutations == std::vector<CellMutation>{{id, 7, 0, 0.0f}});
        } else {
            REQUIRE(accessor->second.mutations.empty());
        }
    };

    require_daughter(3, 0, false);
    require_daughter(4, 0, true);
    require_daughter(5, 1, false);
    require_daughter(6, 1, true);
    require_daughter(7, 2, false);
    require_daughter(8, 2, true);
}

TEST_CASE("Run process info classifies mutation counters", "[Run][Correctness]") {
    CellMap cells;

    Cell first(10);
    first.mutations = {{100, 1, 0, 0.10f}, {101, 2, 0, -0.20f}};
    REQUIRE(cells.insert({10, std::move(first)}));

    Cell second(11);
    second.mutations = {{102, 3, 0, 0.0f}};
    REQUIRE(cells.insert({11, std::move(second)}));

    Cell third(12);
    third.mutations = {{103, 4, 0, 0.05f}};
    REQUIRE(cells.insert({12, std::move(third)}));

    // A gamma mutation type configured as beneficial that realized a negative
    // draw: classification must follow the realized effect, not the config.
    Cell fourth(13);
    fourth.mutations = {{104, 5, 0, -0.15f}};
    REQUIRE(cells.insert({13, std::move(fourth)}));

    // A non-zero effect inside the default neutral band (one float epsilon) is
    // rounding noise of `Cell::fitness` and must not count as beneficial.
    Cell fifth(14);
    fifth.mutations = {{105, 6, 0, 5.0e-8f}};
    REQUIRE(cells.insert({14, std::move(fifth)}));

    std::map<uint8_t, MutationType> mutation_types;
    mutation_types[1] = {0.10f, 0.0f, 1, true};
    mutation_types[2] = {-0.20f, 0.0f, 2, false};
    mutation_types[3] = {0.00f, 0.0f, 3, true};
    mutation_types[4] = {0.05f, 0.0f, 4, false};
    mutation_types[5] = gammaMutation(5, 0.0f, false, MutationEffectDirection::Positive);
    mutation_types[6] = {5.0e-8f, 0.0f, 6, false};

    Graveyard graveyard;
    ecs::Run run(std::move(cells), std::move(mutation_types), std::move(graveyard), {}, {}, 0, 1.0);

    REQUIRE(run.total_mutations == 6);
    REQUIRE(run.driver_mutations == 2);
    REQUIRE(run.positive_mutations == 2);
    REQUIRE(run.negative_mutations == 2);
    REQUIRE(run.neutral_mutations == 2);
    REQUIRE(run.average_mutations == Catch::Approx(6.0 / 5.0));
}

TEST_CASE("Run neutral band is configurable and overridable", "[Run][Correctness]") {
    auto build_run = [](double tolerance) {
        CellMap cells;
        Cell cell(10);
        cell.mutations = {{100, 1, 0, 0.0005f}, {101, 2, 0, 0.002f}, {102, 3, 0, -0.0005f}};
        REQUIRE(cells.insert({10, std::move(cell)}));

        std::map<uint8_t, MutationType> mutation_types;
        mutation_types[1] = {0.0005f, 0.0f, 1, false};
        mutation_types[2] = {0.002f, 0.0f, 2, false};
        mutation_types[3] = {-0.0005f, 0.0f, 3, false};

        Graveyard graveyard;
        return ecs::Run(std::move(cells),
                        std::move(mutation_types),
                        std::move(graveyard),
                        {},
                        {},
                        0,
                        1.0,
                        ecs::TerminationReason::PlannedHorizon,
                        tolerance);
    };

    // Default band: float rounding noise only, so these effects are real.
    const auto strict = build_run(std::numeric_limits<float>::epsilon());
    REQUIRE(strict.positive_mutations == 2);
    REQUIRE(strict.negative_mutations == 1);
    REQUIRE(strict.neutral_mutations == 0);

    // Explicit override: effects up to 1e-3 are treated as neutral drift.
    const auto tolerant = build_run(1.0e-3);
    REQUIRE(tolerant.positive_mutations == 1);
    REQUIRE(tolerant.negative_mutations == 0);
    REQUIRE(tolerant.neutral_mutations == 2);
}

TEST_CASE("Run handles empty populations without invalid averages", "[Run][Correctness]") {
    CellMap cells;
    Graveyard graveyard;

    ecs::Run run(std::move(cells), {}, std::move(graveyard), {}, {}, 0, 0.0);

    REQUIRE(run.total_mutations == 0);
    REQUIRE(run.average_mutations == Catch::Approx(0.0));
    REQUIRE(run.total_mutations_memory == 0);
    REQUIRE(run.total_cell_memory_usage == 0);
}

TEST_CASE("Run builds compressed phylogenetic tree without changing lineage leaf", "[Run][PhylogeneticTree][Correctness]") {
    CellMap cells;

    Cell leaf(3);
    leaf.parent_id = 2;
    REQUIRE(cells.insert({3, std::move(leaf)}));

    Graveyard graveyard;
    REQUIRE(graveyard.insert({1, {0, 1.0}}));
    REQUIRE(graveyard.insert({2, {1, 2.0}}));

    ecs::Run run(std::move(cells), {}, std::move(graveyard), {}, {}, 2, 3.0);

    auto require_node = [&](uint32_t id, uint32_t parent_id, double death_time) {
        tbb::concurrent_hash_map<uint32_t, ecs::NodeData>::const_accessor accessor;
        REQUIRE(run.phylogenetic_tree.find(accessor, id));
        REQUIRE(accessor->second.parent_id == parent_id);
        REQUIRE(accessor->second.death_time == Catch::Approx(death_time));
    };

    require_node(0, 0, 0.0);
    require_node(3, 0, 0.0);

    tbb::concurrent_hash_map<uint32_t, ecs::NodeData>::const_accessor removed_accessor;
    REQUIRE_FALSE(run.phylogenetic_tree.find(removed_accessor, 1));
    REQUIRE_FALSE(run.phylogenetic_tree.find(removed_accessor, 2));
    REQUIRE(run.phylogenetic_tree.size() == 2);
}

TEST_CASE("SimulationEngine creates memory log directory when missing", "[SimulationEngine][MemoryLog]") {
    const auto output_path = std::filesystem::path("/tmp/test_sim_auto_memory_log");
    std::filesystem::remove_all(output_path);

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0;
    config->initial_population = 8;
    config->env_capacity = 100000;
    config->steps = 1;
    config->stat_res = 1;
    config->popul_res = 1000000;
    config->output_path = output_path.string();
    config->verbosity = 0;

    size_t living_cells = 0;
    {
        SimulationEngine engine(config);
        auto runData = engine.run(1);
        living_cells = runData.cells.size();
    }

    const auto memory_log_path = output_path / "statistics" / "memory_log.csv";
    REQUIRE(std::filesystem::exists(memory_log_path));

    std::ifstream memory_log(memory_log_path);
    REQUIRE(memory_log.is_open());

    std::string header;
    std::getline(memory_log, header);
    REQUIRE(header == "Tau,RSS_KB,Cells_Count,Graveyard_Count,Estimated_Cells_KB,Estimated_Graveyard_KB");

    std::string row;
    std::getline(memory_log, row);
    REQUIRE_FALSE(row.empty());

    std::vector<std::string> columns;
    std::stringstream row_stream(row);
    for (std::string column; std::getline(row_stream, column, ',');) {
        columns.push_back(column);
    }

    REQUIRE(columns.size() == 6);
    REQUIRE(columns[0] == "1");
    REQUIRE(columns[2] == std::to_string(living_cells));

    memory_log.close();
    std::filesystem::remove_all(output_path);
}

TEST_CASE("SimulationEngine Core Processing", "[SimulationEngine]") {
    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0; // Set tau_step to 1.0 so each step increments tau by 1
    config->initial_population = 100;
    config->env_capacity = 10000;
    config->steps = 10;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = testTempString("test_sim");

    // Create output dirs to prevent memory log warning
    std::filesystem::create_directories(testTempPath("test_sim") / "statistics");

    SimulationEngine engine(config);
    auto runData = engine.run(10); // Runs 10 steps, tau goes from 1.0 to 10.0
    
    REQUIRE(runData.cells.size() > 0);
    // Because stat_res = 1 and tau hits 1, 2, ..., 10, it should snapshot 10 times.
    REQUIRE(runData.generational_stat_report.size() == 10);
    REQUIRE(runData.generational_popul_report.size() == 10);
    const auto snapshot_path =
        std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin";
    REQUIRE(std::filesystem::exists(snapshot_path));
    const auto snapshot = read_population_snapshot(snapshot_path);
    REQUIRE_FALSE(snapshot.empty());
    REQUIRE(std::all_of(snapshot.begin(), snapshot.end(), [](const auto& cell) {
        return cell.position_valid == 0;
    }));
}

TEST_CASE("SimulationEngine writes final snapshots near integer tau boundaries", "[SimulationEngine][PopulationSnapshotIO][Correctness]") {
    const auto output_path = testTempPath("test_sim_fractional_final_snapshot");
    std::filesystem::remove_all(output_path);

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 0.1;
    config->initial_population = 8;
    config->env_capacity = 100000;
    config->steps = 10;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = output_path.string();
    config->verbosity = 0;

    SimulationEngine engine(config);
    auto runData = engine.run(config->steps);

    REQUIRE(runData.generational_stat_report.size() == 1);
    REQUIRE(runData.generational_popul_report.size() == 1);
    REQUIRE(std::filesystem::exists(output_path / "population_data" / "population_generation_1.bin"));

    std::filesystem::remove_all(output_path);
}

TEST_CASE("Last periodic population snapshot matches phylogenetic tree living leaves",
          "[SimulationEngine][PhylogeneticTree][Correctness]") {
    const auto output_path = testTempPath("test_sim_final_popul_matches_tree");
    std::filesystem::remove_all(output_path);
    std::filesystem::create_directories(output_path / "statistics");
    std::filesystem::create_directories(output_path / "population_data");
    std::filesystem::create_directories(output_path / "phylogeny");

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0;
    config->initial_population = 40;
    config->env_capacity = 100000;
    config->steps = 25;
    config->stat_res = 1;
    // One population snapshot per integer generation, so the last periodic snapshot
    // lands on the terminal generation and must describe the terminal living cells.
    config->popul_res = 1;
    config->output_path = output_path.string();
    config->verbosity = 0;
    config->mutations.push_back({0.05f, 0.02f, 1, true});

    SimulationEngine engine(config);
    auto runData = engine.run(config->steps);

    REQUIRE(runData.generational_popul_report.size() == 25);
    const auto& [final_gen, final_cells] = runData.generational_popul_report.back();
    REQUIRE(final_gen == 25);
    REQUIRE(final_cells.size() == runData.cells.size());
    REQUIRE(final_cells.size() > 0);

    const auto snapshot_path =
        output_path / "population_data" / ("population_generation_" + std::to_string(final_gen) + ".bin");
    REQUIRE(std::filesystem::exists(snapshot_path));

    for (const auto& [cell_id, _cell] : final_cells) {
        tbb::concurrent_hash_map<uint32_t, ecs::NodeData>::const_accessor tree_accessor;
        REQUIRE(runData.phylogenetic_tree.find(tree_accessor, cell_id));
        REQUIRE(tree_accessor->second.death_time == Catch::Approx(0.0));

        CellMap::const_accessor cell_accessor;
        REQUIRE(runData.cells.find(cell_accessor, cell_id));
    }

    std::filesystem::remove_all(output_path);
}

TEST_CASE("Deterministic gamma sampler matches its requested moments", "[Determinism][Gamma]") {
    using namespace CellEvoX::deterministic_rng;
    constexpr uint32_t sample_count = 20000;

    auto moments = [](double shape, double scale) {
        double sum = 0.0;
        double sum_sq = 0.0;
        for (uint32_t i = 0; i < sample_count; ++i) {
            const double sample = gamma01(2026, 7, 1000 + i, kStreamMutationEffect, shape, scale);
            REQUIRE(sample > 0.0);
            sum += sample;
            sum_sq += sample * sample;
        }
        const double mean = sum / sample_count;
        return std::pair<double, double>{mean, sum_sq / sample_count - mean * mean};
    };

    // shape = (mu/sigma)^2 = 6.25, scale = sigma^2/mu = 0.008 for mu=0.05, sigma=0.02.
    const auto [mean, variance] = moments(6.25, 0.008);
    REQUIRE(mean == Catch::Approx(0.05).epsilon(0.01));
    REQUIRE(variance == Catch::Approx(0.0004).epsilon(0.05));

    // shape < 1 exercises the U^(1/shape) boost path.
    const auto [small_shape_mean, small_shape_variance] = moments(0.5, 1.0);
    REQUIRE(small_shape_mean == Catch::Approx(0.5).epsilon(0.01));
    REQUIRE(small_shape_variance == Catch::Approx(0.5).epsilon(0.05));

    // Counter-based draws: same key repeats, another substream slot differs.
    const uint64_t slot0 = substream(kStreamMutationEffect, 0);
    const uint64_t slot1 = substream(kStreamMutationEffect, 1);
    REQUIRE(gamma01(2026, 7, 42, slot0, 6.25, 0.008) ==
            gamma01(2026, 7, 42, slot0, 6.25, 0.008));
    REQUIRE(gamma01(2026, 7, 42, slot0, 6.25, 0.008) !=
            gamma01(2026, 7, 42, slot1, 6.25, 0.008));
}

TEST_CASE("Simulation Determinism", "[Determinism]") {
    auto config1 = std::make_shared<SimulationConfig>();
    config1->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config1->tau_step = 0.05;
    config1->seed = 42;
    config1->initial_population = 100;
    config1->env_capacity = 1000;
    config1->steps = 100;
    config1->stat_res = 1;
    config1->popul_res = 10;
    config1->output_path = testTempString("test_sim1");
    config1->mutations.push_back({0.1f, 0.05f, 1, false});

    auto config2 = std::make_shared<SimulationConfig>();
    *config2 = *config1; // exact copy
    config2->output_path = testTempString("test_sim2");

    SimulationEngine engine1(config1);
    auto runData1 = engine1.run(100);

    SimulationEngine engine2(config2);
    auto runData2 = engine2.run(100);

    // Verify sizes
    REQUIRE(runData1.generational_stat_report.size() == runData2.generational_stat_report.size());
    
    // Verify values
    for(size_t i = 0; i < runData1.generational_stat_report.size(); ++i) {
        REQUIRE(runData1.generational_stat_report[i].mean_fitness == runData2.generational_stat_report[i].mean_fitness);
        REQUIRE(runData1.generational_stat_report[i].total_living_cells == runData2.generational_stat_report[i].total_living_cells);
    }
}

inline void require_approx(double actual, double expected, double margin = 1e-6) {
    if (std::isnan(actual) && std::isnan(expected)) return;
    REQUIRE(std::abs(actual - expected) <= margin);
}

TEST_CASE("SimulationEngine stochastic population step is deterministic across worker counts",
          "[SimulationEngine][Determinism][Parallel]") {
    const bool hybrid = GENERATE(false, true);
    CAPTURE(hybrid);
    auto make_config = [hybrid](const std::string& output_path) {
        auto config = std::make_shared<SimulationConfig>();
        config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
        config->tau_step = 0.02;
        config->seed = 2026;
        config->initial_population = 500;
        config->env_capacity = 5000;
        config->steps = 80;
        config->stat_res = 1;
        config->popul_res = 1000000;
        config->output_path = output_path;
        config->verbosity = 0;
        config->mutations.push_back({0.05f, 0.02f, 1, true});
        config->mutations.push_back({-0.02f, 0.01f, 2, false});
        config->mutations.push_back(
            gammaMutation(3, 0.02f, false, MutationEffectDirection::Positive));
        config->mutations.push_back(
            gammaMutation(4, 0.01f, true, MutationEffectDirection::Negative));
        if (hybrid) {
            config->mutations.push_back(poissonMutation(5));
        }
        return config;
    };

    auto run_with_threads = [&](int parallelism, const std::string& output_name) {
        auto config = make_config(testTempString(output_name));
        std::filesystem::remove_all(config->output_path);
        tbb::global_control control(tbb::global_control::max_allowed_parallelism, parallelism);
        SimulationEngine engine(config);
        return engine.run(config->steps);
    };

    auto single_thread_run = run_with_threads(1, "test_sim_stochastic_parallel_det_1");
    auto four_thread_run = run_with_threads(4, "test_sim_stochastic_parallel_det_4");

    REQUIRE(single_thread_run.generational_stat_report.size() ==
            four_thread_run.generational_stat_report.size());
    for (size_t i = 0; i < single_thread_run.generational_stat_report.size(); ++i) {
        const auto& lhs = single_thread_run.generational_stat_report[i];
        const auto& rhs = four_thread_run.generational_stat_report[i];
        require_approx(lhs.tau, rhs.tau);
        require_approx(lhs.mean_fitness, rhs.mean_fitness);
        require_approx(lhs.fitness_variance, rhs.fitness_variance);
        require_approx(lhs.mean_mutations, rhs.mean_mutations);
        require_approx(lhs.mutations_variance, rhs.mutations_variance);
        REQUIRE(lhs.total_living_cells == rhs.total_living_cells);
    }

    REQUIRE(single_thread_run.cells.size() == four_thread_run.cells.size());
    for (const auto& [cell_id, cell] : single_thread_run.cells) {
        CellMap::const_accessor accessor;
        REQUIRE(four_thread_run.cells.find(accessor, cell_id));
        REQUIRE(accessor->second.parent_id == cell.parent_id);
        REQUIRE(accessor->second.fitness == cell.fitness);
        REQUIRE(accessor->second.mutations == cell.mutations);
    }

    bool saw_gamma_effect = false;
    for (const auto& [cell_id, cell] : single_thread_run.cells) {
        for (const auto& mutation : cell.mutations) {
            if (mutation.mutation_type != 3 && mutation.mutation_type != 4) continue;
            saw_gamma_effect = true;
            const float sign = mutation.mutation_type == 3 ? 1.0f : -1.0f;
            REQUIRE(mutation.effect * sign > 0.0f);
            REQUIRE(std::abs(mutation.effect) <= 0.2f);
        }
    }
    REQUIRE(saw_gamma_effect);

    REQUIRE(single_thread_run.cells_graveyard.size() == four_thread_run.cells_graveyard.size());
    for (const auto& [cell_id, graveyard_entry] : single_thread_run.cells_graveyard) {
        Graveyard::const_accessor accessor;
        REQUIRE(four_thread_run.cells_graveyard.find(accessor, cell_id));
        REQUIRE(accessor->second.first == graveyard_entry.first);
        require_approx(accessor->second.second, graveyard_entry.second);
    }
}

inline std::vector<char> read_binary_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    REQUIRE(in.is_open());

    in.seekg(0, std::ios::end);
    const std::streamsize size = in.tellg();
    REQUIRE(size >= 0);
    in.seekg(0, std::ios::beg);

    std::vector<char> bytes(static_cast<size_t>(size));
    if (size > 0) {
        in.read(bytes.data(), size);
        const bool read_completed = in.good() || in.eof();
        REQUIRE(read_completed);
    }
    return bytes;
}

inline std::vector<CellEvoX::io::PopulationSnapshotRecord> read_population_snapshot(
    const std::filesystem::path& path
) {
    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> snapshot;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(path, header, snapshot));
    return snapshot;
}

TEST_CASE("PopulationSnapshotIO preserves driver-only payload", "[PopulationSnapshotIO]") {
    const auto snapshot_path = testTempPath("test_population_snapshot_driver_payload.bin");
    std::filesystem::remove(snapshot_path);

    const std::vector<CellEvoX::io::PopulationSnapshotRecord> records = {
        {1, 0, 1.0f, 1.0f, 2.0f, 3.0f, 3, 1, 0, 1, {0, 0, 0}},
        {2, 1, 1.1f, 4.0f, 5.0f, 6.0f, 2, 2, 1, 1, {0, 0, 0}}
    };
    const std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> driver_mutations = {
        {101, 1, 0, 0.3f},
        {202, 1, 0, -0.25f},
        {303, 2, 0, 0.0f}
    };

    REQUIRE(CellEvoX::io::writePopulationSnapshot(
        snapshot_path, 12.5, 3, records, driver_mutations));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> loaded_records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> loaded_driver_mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(
        snapshot_path, header, loaded_records, loaded_driver_mutations));

    REQUIRE(header.version == CellEvoX::io::kPopulationSnapshotVersion);
    REQUIRE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE(header.driver_mutation_count == driver_mutations.size());
    REQUIRE(loaded_records.size() == records.size());
    REQUIRE(loaded_driver_mutations.size() == driver_mutations.size());

    REQUIRE(loaded_records[0].mutations_count == 3);
    REQUIRE(loaded_records[0].driver_mutation_count == 1);
    REQUIRE(loaded_records[0].driver_mutation_offset == 0);
    REQUIRE(loaded_records[1].driver_mutation_count == 2);
    REQUIRE(loaded_records[1].driver_mutation_offset == 1);
    REQUIRE(loaded_driver_mutations[0].mutation_id == 101);
    REQUIRE(loaded_driver_mutations[0].effect == Catch::Approx(0.3f));
    REQUIRE(loaded_driver_mutations[1].mutation_id == 202);
    REQUIRE(loaded_driver_mutations[1].effect == Catch::Approx(-0.25f));
    REQUIRE(loaded_driver_mutations[2].mutation_type == 2);
    REQUIRE(loaded_driver_mutations[2].effect == 0.0f);
}

TEST_CASE("PopulationSnapshotIO preserves full mutation payload flag", "[PopulationSnapshotIO]") {
    const auto snapshot_path = testTempPath("test_population_snapshot_full_payload.bin");
    std::filesystem::remove(snapshot_path);

    const std::vector<CellEvoX::io::PopulationSnapshotRecord> records = {
        {1, 0, 1.0f, 1.0f, 2.0f, 3.0f, 2, 2, 0, 1, {0, 0, 0}}
    };
    const std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations = {
        {101, 1, 0, 0.5f},
        {202, 3, 0, -0.25f}
    };

    REQUIRE(CellEvoX::io::writePopulationSnapshot(
        snapshot_path,
        4.0,
        3,
        records,
        mutations,
        CellEvoX::io::MutationPayloadKind::Full));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> loaded_records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> loaded_mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(
        snapshot_path, header, loaded_records, loaded_mutations));

    REQUIRE(CellEvoX::io::hasFullMutationPayload(header));
    REQUIRE_FALSE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE(loaded_records.size() == 1);
    REQUIRE(loaded_mutations.size() == 2);
    REQUIRE(loaded_mutations[0].effect == Catch::Approx(0.5f));
    REQUIRE(loaded_mutations[1].mutation_id == 202);
    REQUIRE(loaded_mutations[1].effect == Catch::Approx(-0.25f));
}

TEST_CASE("RunDataEngine exports full mutation payload from binary snapshots", "[RunDataEngine][PopulationSnapshotIO]") {
    const auto run_dir = testTempPath("test_run_data_engine_full_payload");
    const auto population_dir = run_dir / "population_data";
    std::filesystem::remove_all(run_dir);
    std::filesystem::create_directories(population_dir);

    const std::vector<CellEvoX::io::PopulationSnapshotRecord> records = {
        {7, 3, 1.25f, 1.0f, 2.0f, 3.0f, 2, 2, 0, 1, {0, 0, 0}}
    };
    const std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations = {
        {101, 1, 0, 0.5f},
        {202, 3, 0, -0.25f}
    };
    const auto snapshot_path = population_dir / "population_generation_5.bin";
    REQUIRE(CellEvoX::io::writePopulationSnapshot(
        snapshot_path,
        5.0,
        3,
        records,
        mutations,
        CellEvoX::io::MutationPayloadKind::Full));

    CellEvoX::core::RunDataEngine engine(run_dir.string());
    engine.exportPopulationSnapshotsToCSV();

    const auto csv_path = population_dir / "population_generation_5.csv";
    REQUIRE(std::filesystem::exists(csv_path));

    std::ifstream file(csv_path);
    REQUIRE(file.is_open());

    std::string header_line;
    std::string row_line;
    REQUIRE(std::getline(file, header_line));
    REQUIRE(std::getline(file, row_line));
    REQUIRE(row_line.find("\"(101,1,0.5,0) (202,3,-0.25,0)\"") != std::string::npos);
}

TEST_CASE("RunDataEngine honors full mutation payload flag for in-memory CSV snapshots", "[RunDataEngine]") {
    auto make_config = [](const std::string& output_path, bool full_payload) {
        auto config = std::make_shared<SimulationConfig>();
        config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
        config->tau_step = 1.0;
        config->seed = 31;
        config->initial_population = 64;
        config->env_capacity = 1000;
        config->steps = 1;
        config->stat_res = 1;
        config->popul_res = 1;
        config->output_path = output_path;
        config->full_mutation_payload = full_payload;
        config->verbosity = 0;
        config->mutations.push_back({0.0f, 1.0f, 2, false});
        return config;
    };

    auto export_csv = [](std::shared_ptr<SimulationConfig> config) {
        std::filesystem::remove_all(config->output_path);
        std::filesystem::create_directories(std::filesystem::path(config->output_path) / "statistics");

        SimulationEngine engine(config);
        auto runData = engine.run(1);
        auto run = std::make_shared<ecs::Run>(std::move(runData));
        CellEvoX::core::RunDataEngine data_engine(config, run, "");
        data_engine.exportPopulationSnapshotsToCSV();

        const auto csv_path =
            std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.csv";
        REQUIRE(std::filesystem::exists(csv_path));

        std::ifstream file(csv_path);
        REQUIRE(file.is_open());
        std::stringstream buffer;
        buffer << file.rdbuf();
        return buffer.str();
    };

    const auto driver_only_csv =
        export_csv(make_config(testTempString("test_run_data_engine_driver_only_ram_csv"), false));
    // Mutation entries are "(id,type,effect,slot)"; the configured effect here is 0.
    REQUIRE(driver_only_csv.find(",2,0,0)") == std::string::npos);

    const auto full_payload_csv =
        export_csv(make_config(testTempString("test_run_data_engine_full_ram_csv"), true));
    REQUIRE(full_payload_csv.find(",2,0,0)") != std::string::npos);
}

TEST_CASE("SimulationEngine writes driver-only mutation payload snapshots in 2D", "[SimulationEngine][PopulationSnapshotIO]") {
    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0;
    config->seed = 23;
    config->initial_population = 16;
    config->env_capacity = 1000;
    config->steps = 1;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = testTempString("test_sim_2d_driver_snapshot");
    config->verbosity = 0;
    config->full_mutation_payload = false;
    config->mutations.push_back({0.1f, 1.0f, 1, true});
    config->mutations.push_back({-0.05f, 0.0f, 2, false});

    std::filesystem::remove_all(config->output_path);
    std::filesystem::create_directories(std::filesystem::path(config->output_path) / "statistics");

    SimulationEngine engine(config);
    auto runData = engine.run(1);

    REQUIRE(runData.generational_stat_report.size() == 1);
    const auto snapshot_path =
        std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin";
    REQUIRE(std::filesystem::exists(snapshot_path));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(snapshot_path, header, records, mutations));
    REQUIRE(header.spatial_dimensions == 0);
    REQUIRE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE_FALSE(CellEvoX::io::hasFullMutationPayload(header));
    REQUIRE_FALSE(records.empty());
    REQUIRE(std::all_of(records.begin(), records.end(), [](const auto& record) {
        return record.position_valid == 0;
    }));
    REQUIRE_FALSE(mutations.empty());
    REQUIRE(std::all_of(mutations.begin(), mutations.end(), [](const auto& mutation) {
        return mutation.mutation_type == 1;
    }));
}

TEST_CASE("SimulationEngine writes full mutation payload snapshots when enabled in 2D", "[SimulationEngine][PopulationSnapshotIO]") {
    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0;
    config->seed = 29;
    config->initial_population = 64;
    config->env_capacity = 1000;
    config->steps = 1;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = testTempString("test_sim_2d_full_snapshot");
    config->full_mutation_payload = true;
    config->verbosity = 0;
    config->mutations.push_back({0.0f, 1.0f, 2, false});

    std::filesystem::remove_all(config->output_path);
    std::filesystem::create_directories(std::filesystem::path(config->output_path) / "statistics");

    SimulationEngine engine(config);
    auto runData = engine.run(1);

    REQUIRE(runData.generational_stat_report.size() == 1);
    const auto snapshot_path =
        std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin";
    REQUIRE(std::filesystem::exists(snapshot_path));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(snapshot_path, header, records, mutations));
    REQUIRE(header.spatial_dimensions == 0);
    REQUIRE(CellEvoX::io::hasFullMutationPayload(header));
    REQUIRE_FALSE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE_FALSE(records.empty());
    REQUIRE_FALSE(mutations.empty());
    REQUIRE(std::all_of(mutations.begin(), mutations.end(), [](const auto& mutation) {
        return mutation.mutation_type == 2;
    }));
}

inline bool snapshot_within_domain(
    const std::vector<CellEvoX::io::PopulationSnapshotRecord>& snapshot,
    float domain_size
) {
    return std::all_of(snapshot.begin(), snapshot.end(), [&](const CellEvoX::io::PopulationSnapshotRecord& cell) {
        return cell.x >= 0.0f && cell.x <= domain_size &&
               cell.y >= 0.0f && cell.y <= domain_size &&
               cell.z >= 0.0f && cell.z <= domain_size;
    });
}

TEST_CASE("Simulation snapshots report unstandardized third and fourth central moments",
          "[Correctness][CentralMoments]") {
    const bool spatial = GENERATE(false, true);
    const bool with_mutation = GENERATE(false, true);
    CAPTURE(spatial, with_mutation);

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = spatial ? SimulationType::SPATIAL_3D_CAPACITY
                               : SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 1.0;
    config->seed = 3;
    config->initial_population = 3;
    config->env_capacity = 100;
    config->steps = 1;
    config->popul_res = 2;
    config->verbosity = 0;
    config->output_path = testTempString("test_sim_central_moments");
    if (with_mutation) {
        config->mutations.push_back({0.5f, 1.0f, 1, true});
    }
    std::filesystem::create_directories(std::filesystem::path(config->output_path) / "statistics");

    // At this seed exactly one founder divides and the other two survive.
    // With mutation enabled one daughter has fitness 1.5 and one mutation.
    // The other three cells retain fitness 1.0 and zero mutations in both cases.
    const auto run = spatial ? SimulationEngine3DCapacity(config).run(1)
                             : SimulationEngine(config).run(1);
    REQUIRE(run.generational_stat_report.size() == 1);
    const auto& stat = run.generational_stat_report.front();
    REQUIRE(stat.total_living_cells == 4);
    CHECK(stat.fitness_variance == (with_mutation ? 3.0 / 64.0 : 0.0));
    CHECK(stat.mutations_variance == (with_mutation ? 3.0 / 16.0 : 0.0));
    CHECK(stat.fitness_third_central_moment == (with_mutation ? 3.0 / 256.0 : 0.0));
    CHECK(stat.fitness_fourth_central_moment == (with_mutation ? 21.0 / 4096.0 : 0.0));
    CHECK(stat.mutations_third_central_moment == (with_mutation ? 3.0 / 32.0 : 0.0));
    CHECK(stat.mutations_fourth_central_moment == (with_mutation ? 21.0 / 256.0 : 0.0));
}

TEST_CASE("Algorithmic Correctness Baseline", "[Correctness]") {
    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::STOCHASTIC_TAU_LEAP;
    config->tau_step = 0.05;
    config->seed = 42;
    config->initial_population = 100;
    config->env_capacity = 1000;
    config->steps = 100;
    config->stat_res = 1;
    config->popul_res = 10;
    config->output_path = testTempString("test_sim_correctness");
    config->mutations.push_back({0.1f, 0.05f, 1, false});

    SimulationEngine engine(config);
    auto runData = engine.run(100);

    std::string baseline_path = "";
#ifdef CELLEVOX_SOURCE_DIR
    std::filesystem::path source_dir(CELLEVOX_SOURCE_DIR);
    std::filesystem::path macro_path = source_dir / "tests" / "benchmarks" / "correctness_baseline.json";
    baseline_path = macro_path.string();
#endif

    if (baseline_path.empty() || !std::filesystem::exists(std::filesystem::path(baseline_path).parent_path())) {
        std::filesystem::path current_dir = std::filesystem::current_path();
        while (current_dir != current_dir.parent_path()) {
            std::filesystem::path test_path = current_dir / "tests" / "benchmarks" / "correctness_baseline.json";
            if (std::filesystem::exists(test_path.parent_path())) {
                baseline_path = test_path.string();
                break;
            }
            std::filesystem::path test_path_alt = current_dir / "CellEvoX" / "tests" / "benchmarks" / "correctness_baseline.json";
            if (std::filesystem::exists(test_path_alt.parent_path())) {
                baseline_path = test_path_alt.string();
                break;
            }
            current_dir = current_dir.parent_path();
        }
    }

    // Check if we should update the baseline
    if (const char* update_flag = std::getenv("CELLEVOX_UPDATE_BASELINE")) {
        if (std::string(update_flag) == "1") {
            if (baseline_path.empty()) baseline_path = "tests/benchmarks/correctness_baseline.json";
            nlohmann::json j_array = nlohmann::json::array();
            for (const auto& stat : runData.generational_stat_report) {
                j_array.push_back({
                    {"tau", stat.tau},
                    {"mean_fitness", stat.mean_fitness},
                    {"fitness_variance", stat.fitness_variance},
                    {"mean_mutations", stat.mean_mutations},
                    {"mutations_variance", stat.mutations_variance},
                    {"total_living_cells", stat.total_living_cells},
                    {"fitness_third_central_moment", stat.fitness_third_central_moment},
                    {"fitness_fourth_central_moment", stat.fitness_fourth_central_moment},
                    {"mutations_third_central_moment", stat.mutations_third_central_moment},
                    {"mutations_fourth_central_moment", stat.mutations_fourth_central_moment}
                });
            }
            std::filesystem::create_directories(std::filesystem::path(baseline_path).parent_path());
            std::ofstream out(baseline_path);
            out << j_array.dump(2);
            SUCCEED("Correctness baseline generated successfully.");
            return;
        }
    }

    // Otherwise, compare against baseline
    REQUIRE(!baseline_path.empty());
    REQUIRE(std::filesystem::exists(baseline_path));
    std::ifstream in(baseline_path);
    nlohmann::json j_baseline;
    in >> j_baseline;

    REQUIRE(j_baseline.is_array());
    REQUIRE(j_baseline.size() == runData.generational_stat_report.size());

    for (size_t i = 0; i < runData.generational_stat_report.size(); ++i) {
        const auto& actual = runData.generational_stat_report[i];
        const auto& expected = j_baseline[i];

        require_approx(actual.tau, expected["tau"].get<double>());
        require_approx(actual.mean_fitness, expected["mean_fitness"].get<double>());
        require_approx(actual.fitness_variance, expected["fitness_variance"].get<double>());
        require_approx(actual.mean_mutations, expected["mean_mutations"].get<double>());
        require_approx(actual.mutations_variance, expected["mutations_variance"].get<double>());
        REQUIRE(actual.total_living_cells == expected["total_living_cells"].get<size_t>());
        require_approx(actual.fitness_third_central_moment,
                       expected["fitness_third_central_moment"].get<double>());
        require_approx(actual.fitness_fourth_central_moment,
                       expected["fitness_fourth_central_moment"].get<double>());
        require_approx(actual.mutations_third_central_moment,
                       expected["mutations_third_central_moment"].get<double>());
        require_approx(actual.mutations_fourth_central_moment,
                       expected["mutations_fourth_central_moment"].get<double>());
    }
}

TEST_CASE("SimulationEngine3DCapacity matches non-spatial population events", "[SimulationEngine3DCapacity][Determinism]") {
    constexpr uint8_t poisson_type_id = 3;
    const bool hybrid = GENERATE(false, true);
    const size_t workers = GENERATE(1u, 4u);
    CAPTURE(hybrid, workers);
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, workers);

    auto make_config = [hybrid](SimulationType type, const std::string& output_path) {
        auto config = std::make_shared<SimulationConfig>();
        config->sim_type = type;
        config->tau_step = 0.05;
        config->seed = 777;
        config->initial_population = 100;
        config->env_capacity = 1000;
        config->steps = 100;
        config->stat_res = 1;
        config->popul_res = 1;
        config->graveyard_pruning_interval = 2;
        config->output_path = output_path;
        config->spatial_domain_size = 32.0f;
        config->spring_constant = 0.2f;
        config->mech_dt = 0.05f;
        config->mech_substeps = 1;
        config->epsilon = 0.1f;
        config->verbosity = 0;
        config->mutations.push_back({0.1f, 0.05f, 1, true});
        config->mutations.push_back({-0.05f, 0.02f, 2, false});
        if (hybrid) {
            config->mutations.push_back(poissonMutation(poisson_type_id));
        }
        return config;
    };

    auto config_base = make_config(SimulationType::STOCHASTIC_TAU_LEAP, testTempString("test_sim_base_parity"));
    auto config_3d = make_config(SimulationType::SPATIAL_3D_CAPACITY, testTempString("test_sim_3d_capacity_parity"));

    std::filesystem::remove_all(config_base->output_path);
    std::filesystem::remove_all(config_3d->output_path);
    std::filesystem::create_directories(config_base->output_path + "/statistics");
    std::filesystem::create_directories(config_3d->output_path + "/statistics");

    SimulationEngine engine_base(config_base);
    auto run_base = engine_base.run(100);

    SimulationEngine3DCapacity engine_3d(config_3d);
    auto run_3d = engine_3d.run(100);

    REQUIRE(run_base.generational_stat_report.size() == run_3d.generational_stat_report.size());
    for (size_t i = 0; i < run_base.generational_stat_report.size(); ++i) {
        const auto& lhs = run_base.generational_stat_report[i];
        const auto& rhs = run_3d.generational_stat_report[i];
        require_approx(lhs.tau, rhs.tau);
        require_approx(lhs.mean_fitness, rhs.mean_fitness);
        require_approx(lhs.fitness_variance, rhs.fitness_variance);
        require_approx(lhs.mean_mutations, rhs.mean_mutations);
        require_approx(lhs.mutations_variance, rhs.mutations_variance);
        require_approx(lhs.fitness_third_central_moment, rhs.fitness_third_central_moment);
        require_approx(lhs.fitness_fourth_central_moment, rhs.fitness_fourth_central_moment);
        require_approx(lhs.mutations_third_central_moment, rhs.mutations_third_central_moment);
        require_approx(lhs.mutations_fourth_central_moment, rhs.mutations_fourth_central_moment);
        REQUIRE(lhs.total_living_cells == rhs.total_living_cells);
    }

    REQUIRE(run_base.total_deaths == run_3d.total_deaths);
    REQUIRE(run_base.cells.size() == run_3d.cells.size());
    bool saw_poisson_mutation_after_slot_zero = false;
    for (const auto& [cell_id, cell] : run_base.cells) {
        CellMap::const_accessor accessor;
        REQUIRE(run_3d.cells.find(accessor, cell_id));
        REQUIRE(accessor->second.parent_id == cell.parent_id);
        REQUIRE(accessor->second.fitness == cell.fitness);
        REQUIRE(accessor->second.mutations == cell.mutations);
        if (hybrid && !saw_poisson_mutation_after_slot_zero) {
            saw_poisson_mutation_after_slot_zero =
                std::any_of(cell.mutations.begin(), cell.mutations.end(), [](const auto& mutation) {
                    return mutation.mutation_type == poisson_type_id && mutation.slot > 0;
                });
        }
    }
    if (hybrid) {
        REQUIRE(saw_poisson_mutation_after_slot_zero);
    }

    REQUIRE(run_base.cells_graveyard.size() == run_3d.cells_graveyard.size());
    for (const auto& [cell_id, graveyard_entry] : run_base.cells_graveyard) {
        Graveyard::const_accessor accessor;
        REQUIRE(run_3d.cells_graveyard.find(accessor, cell_id));
        REQUIRE(accessor->second.first == graveyard_entry.first);
        require_approx(accessor->second.second, graveyard_entry.second);
    }
}

TEST_CASE("SimulationEngine3DCapacity writes spatial driver-mutation snapshots", "[SimulationEngine3DCapacity]") {
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, 1);

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::SPATIAL_3D_CAPACITY;
    config->tau_step = 1.0;
    config->seed = 17;
    config->initial_population = 16;
    config->env_capacity = 1000;
    config->steps = 1;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = testTempString("test_sim_3d_capacity_snapshot");
    config->spatial_domain_size = 20.0f;
    config->spring_constant = 0.2f;
    config->mech_dt = 0.05f;
    config->mech_substeps = 1;
    config->epsilon = 0.1f;
    config->verbosity = 0;
    config->full_mutation_payload = false;
    config->mutations.push_back({0.1f, 1.0f, 1, true});

    std::filesystem::remove_all(config->output_path);
    std::filesystem::create_directories(config->output_path);

    SimulationEngine3DCapacity engine(config);
    auto runData = engine.run(1);

    REQUIRE(runData.generational_stat_report.size() == 1);
    const auto snapshot_path =
        std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin";
    REQUIRE(std::filesystem::exists(snapshot_path));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(snapshot_path, header, records, mutations));
    REQUIRE(header.spatial_dimensions == 3);
    REQUIRE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE_FALSE(CellEvoX::io::hasFullMutationPayload(header));
    REQUIRE_FALSE(records.empty());
    REQUIRE(std::all_of(records.begin(), records.end(), [](const auto& record) {
        return record.position_valid == 1;
    }));
    REQUIRE(snapshot_within_domain(records, config->spatial_domain_size));
    REQUIRE_FALSE(mutations.empty());
    REQUIRE(std::all_of(mutations.begin(), mutations.end(), [](const auto& mutation) {
        return mutation.mutation_type == 1;
    }));
}

TEST_CASE("SimulationEngine3DCapacity writes full mutation payload snapshots when enabled", "[SimulationEngine3DCapacity]") {
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, 1);

    auto config = std::make_shared<SimulationConfig>();
    config->sim_type = SimulationType::SPATIAL_3D_CAPACITY;
    config->tau_step = 1.0;
    config->seed = 19;
    config->initial_population = 64;
    config->env_capacity = 1000;
    config->steps = 1;
    config->stat_res = 1;
    config->popul_res = 1;
    config->output_path = testTempString("test_sim_3d_capacity_full_snapshot");
    config->spatial_domain_size = 20.0f;
    config->spring_constant = 0.2f;
    config->mech_dt = 0.05f;
    config->mech_substeps = 1;
    config->epsilon = 0.1f;
    config->full_mutation_payload = true;
    config->verbosity = 0;
    config->mutations.push_back({0.0f, 1.0f, 2, false});

    std::filesystem::remove_all(config->output_path);
    std::filesystem::create_directories(config->output_path);

    SimulationEngine3DCapacity engine(config);
    auto runData = engine.run(1);

    REQUIRE(runData.generational_stat_report.size() == 1);
    const auto snapshot_path =
        std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin";
    REQUIRE(std::filesystem::exists(snapshot_path));

    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutations;
    REQUIRE(CellEvoX::io::readPopulationSnapshot(snapshot_path, header, records, mutations));
    REQUIRE(header.spatial_dimensions == 3);
    REQUIRE(CellEvoX::io::hasFullMutationPayload(header));
    REQUIRE_FALSE(CellEvoX::io::hasDriverMutationPayload(header));
    REQUIRE_FALSE(records.empty());
    REQUIRE(snapshot_within_domain(records, config->spatial_domain_size));
    REQUIRE_FALSE(mutations.empty());
    REQUIRE(std::all_of(mutations.begin(), mutations.end(), [](const auto& mutation) {
        return mutation.mutation_type == 2;
    }));
}

TEST_CASE("SimulationEngine3DCapacity mechanics are deterministic across worker counts", "[SimulationEngine3DCapacity][Determinism][Parallel]") {
    auto make_config = [](const std::string& output_path) {
        auto config = std::make_shared<SimulationConfig>();
        config->sim_type = SimulationType::SPATIAL_3D_CAPACITY;
        config->tau_step = 1.0;
        config->seed = 2026;
        config->initial_population = 64;
        config->env_capacity = 0;
        config->steps = 1;
        config->stat_res = 1;
        config->popul_res = 1;
        config->output_path = output_path;
        config->spatial_domain_size = 8.0f;
        config->spring_constant = 0.35f;
        config->mech_dt = 0.08f;
        config->mech_substeps = 3;
        config->epsilon = 0.1f;
        config->verbosity = 0;
        return config;
    };

    auto run_snapshot = [&](int parallelism, const std::string& output_name) {
        auto config = make_config(testTempString(output_name));
        std::filesystem::remove_all(config->output_path);
        std::filesystem::create_directories(config->output_path);

        {
            tbb::global_control control(tbb::global_control::max_allowed_parallelism, parallelism);
            SimulationEngine3DCapacity engine(config);
            auto runData = engine.run(config->steps);
            REQUIRE(runData.cells.size() == config->initial_population);
        }

        return read_binary_file(
            std::filesystem::path(config->output_path) / "population_data" / "population_generation_1.bin");
    };

    const auto single_thread_snapshot = run_snapshot(1, "test_sim_3d_capacity_parallel_det_1");
    const auto five_thread_snapshot = run_snapshot(5, "test_sim_3d_capacity_parallel_det_5");

    REQUIRE(single_thread_snapshot == five_thread_snapshot);
}


