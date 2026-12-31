#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <memory>
#include <nlohmann/json.hpp>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "core/RunDataEngine.hpp"
#include "io/PopulationSnapshotIO.hpp"
#include "systems/SimulationEngine.hpp"
#include "utils/SimulationConfig.hpp"

namespace {

std::filesystem::path testTempPath(std::string_view name) {
    return std::filesystem::temp_directory_path() / "cellevox_tests" / name;
}

bool fileNonEmpty(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec) && std::filesystem::file_size(path, ec) > 0;
}

std::vector<std::string> readLines(const std::filesystem::path& path) {
    std::ifstream file(path);
    REQUIRE(file.is_open());

    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) {
        lines.push_back(line);
    }
    return lines;
}

struct ReferenceOutputDirectory {
    const std::filesystem::path path =
        testTempPath("reference_run_" + std::to_string(std::random_device{}()));

    ReferenceOutputDirectory() {
        std::filesystem::create_directories(path.parent_path());
        REQUIRE(std::filesystem::create_directory(path));
    }

    ~ReferenceOutputDirectory() {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

nlohmann::json readJson(const std::filesystem::path& path) {
    CAPTURE(path.string());
    std::ifstream file(path);
    REQUIRE(file.is_open());
    return nlohmann::json::parse(file);
}

std::vector<std::string> splitReferenceCsvRow(const std::string& line) {
    std::vector<std::string> fields;
    std::size_t start = 0;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '"') {
            quoted = !quoted;
        } else if (line[i] == ',' && !quoted) {
            fields.push_back(line.substr(start, i - start));
            start = i + 1;
        }
    }
    REQUIRE_FALSE(quoted);
    fields.push_back(line.substr(start));
    return fields;
}

double parseReferenceNumber(const std::string& field) {
    std::size_t consumed = 0;
    const double value = std::stod(field, &consumed);
    REQUIRE(consumed == field.size());
    return value;
}

void checkReferenceCsv(const std::filesystem::path& output_path,
                       const std::filesystem::path& expected_path,
                       const std::filesystem::path& file,
                       std::initializer_list<std::string_view> floating_columns,
                       bool sort_rows = false) {
    CAPTURE(file.string());
    auto actual = readLines(output_path / file);
    auto expected = readLines(expected_path / file);
    REQUIRE(actual.size() == expected.size());
    REQUIRE(actual.size() > 1);
    REQUIRE(actual.front() == expected.front());
    const auto columns = splitReferenceCsvRow(expected.front());
    if (sort_rows) {
        // NodeID or CellID is the unique first field, so sort by that prefix.
        std::sort(actual.begin() + 1, actual.end());
        std::sort(expected.begin() + 1, expected.end());
    }

    for (std::size_t row = 1; row < expected.size(); ++row) {
        CAPTURE(row, actual[row], expected[row]);
        const auto actual_fields = splitReferenceCsvRow(actual[row]);
        const auto expected_fields = splitReferenceCsvRow(expected[row]);
        REQUIRE(actual_fields.size() == columns.size());
        REQUIRE(expected_fields.size() == columns.size());
        for (std::size_t col = 0; col < columns.size(); ++col) {
            CAPTURE(columns[col]);
            if (std::find(floating_columns.begin(), floating_columns.end(), columns[col]) !=
                floating_columns.end()) {
                CHECK(parseReferenceNumber(actual_fields[col]) ==
                      Catch::Approx(parseReferenceNumber(expected_fields[col]))
                          .epsilon(1e-5).margin(1e-8));
            } else {
                CHECK(actual_fields[col] == expected_fields[col]);
            }
        }
    }
}

}  // namespace

TEST_CASE("Reference run reproduces the checked-in exports", "[RunDataEngine][ReferenceRun]") {
    const auto example_path = std::filesystem::path(CELLEVOX_SOURCE_DIR).parent_path() /
                              "examples" / "reference_run";
    const auto config_path = example_path / "config.json";
    const auto expected_path = example_path / "expected";
    ReferenceOutputDirectory output;
    auto config = std::make_shared<SimulationConfig>(utils::fromJson(readJson(config_path)));
    config->output_path = output.path.string();

    CellEvoX::core::RunDataEngine data_engine(config, nullptr, config_path.string(), config->tau_step);
    SimulationEngine engine(config);
    data_engine.setRun(std::make_shared<ecs::Run>(engine.run(config->steps)));
    data_engine.exportToCSV();

    const std::filesystem::path output_path(config->output_path);
    auto actual_metadata = readJson(output_path / "run_metadata.json");
    auto expected_metadata = readJson(expected_path / "run_metadata.json");
    for (const char* key : {"terminal_time", "configured_horizon"}) {
        CAPTURE(key);
        CHECK(actual_metadata.at(key).get<double>() ==
              Catch::Approx(expected_metadata.at(key).get<double>()).epsilon(1e-12));
        actual_metadata.erase(key);
        expected_metadata.erase(key);
    }
    CHECK(actual_metadata == expected_metadata);

    checkReferenceCsv(output_path, expected_path, "statistics/generational_statistics.csv",
                      {"Generation", "MeanFitness", "FitnessVariance",
                       "FitnessThirdCentralMoment", "FitnessFourthCentralMoment",
                       "MeanMutations", "MutationsVariance",
                       "MutationsThirdCentralMoment", "MutationsFourthCentralMoment"});
    checkReferenceCsv(output_path, expected_path, "phylogeny/phylogenetic_tree.csv",
                      {"DeathTime"}, true);
    // The fixture uses exactly representable constant effects, so Mutations compares as text.
    checkReferenceCsv(output_path, expected_path, "population_data/population_generation_2.csv",
                      {"Fitness"}, true);
}

TEST_CASE("RunDataEngine exports generational stats and phylogeny CSV files", "[RunDataEngine]") {
    const auto base_output_path = testTempPath("test_run_data_engine_export_to_csv");
    std::filesystem::remove_all(base_output_path);

    CellMap cells;
    Cell cell(1);
    cell.parent_id = 0;
    cell.fitness = 1.25f;
    REQUIRE(cells.insert({1, std::move(cell)}));

    Graveyard graveyard;
    std::vector<StatSnapshot> stats = {
        {0.5, 1.1, 0.2, 2.0, 0.5, 10, 0.01, 0.02, 0.03, 0.04},
        {1.0, 1.2, 0.3, 3.0, 0.6, 11, 0.11, 0.12, 0.13, 0.14},
    };

    auto run = std::make_shared<ecs::Run>(
        std::move(cells),
        std::map<uint8_t, MutationType>{},
        std::move(graveyard),
        std::move(stats),
        std::vector<std::pair<int, CellMap>>{},
        0,
        1.0);

    auto config = std::make_shared<SimulationConfig>();
    config->output_path = base_output_path.string();
    config->verbosity = 0;

    CellEvoX::core::RunDataEngine data_engine(config, run, "");
    data_engine.exportToCSV();

    const auto output_path = std::filesystem::path(config->output_path);
    REQUIRE(std::filesystem::exists(output_path / "statistics" / "generational_statistics.csv"));
    REQUIRE(std::filesystem::exists(output_path / "phylogeny" / "phylogenetic_tree.csv"));
    REQUIRE(std::filesystem::exists(output_path / "run_metadata.json"));

    std::ifstream metadata_file(output_path / "run_metadata.json");
    REQUIRE(metadata_file.is_open());
    nlohmann::json metadata;
    metadata_file >> metadata;
    REQUIRE(metadata.at("termination_reason") == "planned_horizon");
    REQUIRE(metadata.at("termination_verified") == true);
    REQUIRE(metadata.at("terminal_time") == Catch::Approx(1.0));
    REQUIRE(metadata.at("terminal_population") == 1);

    const auto stat_lines = readLines(output_path / "statistics" / "generational_statistics.csv");
    REQUIRE(stat_lines.size() == 3);
    REQUIRE(stat_lines[0] ==
            "Generation,TotalLivingCells,MeanFitness,FitnessVariance,"
            "FitnessThirdCentralMoment,FitnessFourthCentralMoment,"
            "MeanMutations,MutationsVariance,"
            "MutationsThirdCentralMoment,MutationsFourthCentralMoment");
    REQUIRE(stat_lines[1] == "0.5,10,1.1,0.2,0.01,0.02,2,0.5,0.03,0.04");
    REQUIRE(stat_lines[2] == "1,11,1.2,0.3,0.11,0.12,3,0.6,0.13,0.14");

    const auto tree_lines = readLines(output_path / "phylogeny" / "phylogenetic_tree.csv");
    REQUIRE_FALSE(tree_lines.empty());
    REQUIRE(tree_lines[0] == "NodeID,ParentID,ChildSum,DeathTime");
    REQUIRE(std::find(tree_lines.begin(), tree_lines.end(), "0,0,1,0") != tree_lines.end());
    REQUIRE(std::find(tree_lines.begin(), tree_lines.end(), "1,0,1,0") != tree_lines.end());
}

TEST_CASE("RunDataEngine stores and verifies a population-cutoff reason", "[RunDataEngine]") {
    const auto base_output_path = testTempPath("test_run_data_engine_cutoff_metadata");
    std::filesystem::remove_all(base_output_path);

    CellMap cells;
    REQUIRE(cells.insert({1, Cell(1)}));

    auto run = std::make_shared<ecs::Run>(
        std::move(cells),
        std::map<uint8_t, MutationType>{},
        Graveyard{},
        std::vector<StatSnapshot>{},
        std::vector<std::pair<int, CellMap>>{},
        0,
        0.5,
        ecs::TerminationReason::PopulationCutoff);

    auto config = std::make_shared<SimulationConfig>();
    config->output_path = base_output_path.string();
    config->verbosity = 0;
    config->steps = 200;
    config->tau_step = 0.005;
    config->max_population_cutoff = 1;

    CellEvoX::core::RunDataEngine data_engine(config, run, "");
    data_engine.exportToCSV();

    std::ifstream metadata_file(std::filesystem::path(config->output_path) / "run_metadata.json");
    REQUIRE(metadata_file.is_open());
    nlohmann::json metadata;
    metadata_file >> metadata;
    REQUIRE(metadata.at("termination_reason") == "population_cutoff");
    REQUIRE(metadata.at("termination_verified") == true);
    REQUIRE(metadata.at("terminal_time") == Catch::Approx(0.5));
    REQUIRE(metadata.at("terminal_population") == 1);
}

// Regression tests for the `--analyze` postprocessing gap: RunDataEngine(analyze_directory)
// attaches no live ecs::Run, so plotFitnessStatistics/plotMutationsStatistics/
// plotLivingCellsOverGenerations must reconstruct their input from
// statistics/generational_statistics.csv on disk instead of crashing on a null run or silently
// producing nothing. See CellEvoX::core::RunDataEngine::resolveGenerationalStats.

TEST_CASE("RunDataEngine reconstructs general_plots from CSV when no live run is attached",
          "[RunDataEngine][Analyze]") {
    const auto base_output_path = testTempPath("test_run_data_engine_analyze_general_plots");
    std::filesystem::remove_all(base_output_path);
    std::filesystem::create_directories(base_output_path / "statistics");
    std::filesystem::create_directories(base_output_path / "general_plots");

    {
        std::ofstream file(base_output_path / "statistics" / "generational_statistics.csv");
        REQUIRE(file.is_open());
        file << "Generation,TotalLivingCells,MeanFitness,FitnessVariance,"
                "FitnessThirdCentralMoment,FitnessFourthCentralMoment,"
                "MeanMutations,MutationsVariance,"
                "MutationsThirdCentralMoment,MutationsFourthCentralMoment\n";
        file << "0.5,10,1.1,0.2,0.01,0.02,2,0.5,0.03,0.04\n";
        file << "1,11,1.2,0.3,0.11,0.12,3,0.6,0.13,0.14\n";
    }

    // Mirrors `CellEvoX --analyze <dir>`: constructed from a directory path, no ecs::Run set.
    CellEvoX::core::RunDataEngine data_engine(base_output_path.string());

    data_engine.plotLivingCellsOverGenerations();
    data_engine.plotFitnessStatistics();
    data_engine.plotMutationsStatistics();

    const auto plots_dir = base_output_path / "general_plots";
    for (const char* filename : {
             "living_cells_over_generations.png",
             "mean_fitness_over_generations.png",
             "fitness_variance_over_generations.png",
             "fitness_third_central_moment_over_generations.png",
             "fitness_fourth_central_moment_over_generations.png",
             "mean_mutations_over_generations.png",
             "mutations_variance_over_generations.png",
             "mutations_third_central_moment_over_generations.png",
             "mutations_fourth_central_moment_over_generations.png",
         }) {
        INFO("Expected general_plots/" << filename << " to be created and non-empty");
        REQUIRE(fileNonEmpty(plots_dir / filename));
    }
}

TEST_CASE("RunDataEngine skips general_plots without crashing when no data is available",
          "[RunDataEngine][Analyze]") {
    const auto base_output_path =
        testTempPath("test_run_data_engine_analyze_general_plots_missing");
    std::filesystem::remove_all(base_output_path);
    std::filesystem::create_directories(base_output_path / "general_plots");
    // Deliberately no statistics/generational_statistics.csv and no live run attached.

    CellEvoX::core::RunDataEngine data_engine(base_output_path.string());

    // Previously these functions unconditionally dereferenced a (possibly null) `run` pointer.
    // They must now degrade gracefully instead of crashing when there is truly no data source.
    REQUIRE_NOTHROW(data_engine.plotLivingCellsOverGenerations());
    REQUIRE_NOTHROW(data_engine.plotFitnessStatistics());
    REQUIRE_NOTHROW(data_engine.plotMutationsStatistics());

    const auto plots_dir = base_output_path / "general_plots";
    REQUIRE_FALSE(std::filesystem::exists(plots_dir / "living_cells_over_generations.png"));
    REQUIRE_FALSE(std::filesystem::exists(plots_dir / "mean_fitness_over_generations.png"));
    REQUIRE_FALSE(std::filesystem::exists(plots_dir / "mean_mutations_over_generations.png"));
}

TEST_CASE(
    "RunDataEngine reconstructs mutation histograms and VAF diagrams from binary snapshots in "
    "analyze mode",
    "[RunDataEngine][Analyze]") {
    const auto base_output_path = testTempPath("test_run_data_engine_analyze_mutation_plots");
    std::filesystem::remove_all(base_output_path);
    std::filesystem::create_directories(base_output_path / "mutation_histograms");
    std::filesystem::create_directories(base_output_path / "vaf_diagrams");

    using CellEvoX::io::MutationPayloadKind;
    using CellEvoX::io::PopulationSnapshotDriverMutation;
    using CellEvoX::io::PopulationSnapshotRecord;

    const std::vector<PopulationSnapshotRecord> records = {
        {1, 0, 1.0f, 0.0f, 0.0f, 0.0f, 2, 1, 0, 0, {0, 0, 0}},
        {2, 0, 1.0f, 0.0f, 0.0f, 0.0f, 1, 1, 1, 0, {0, 0, 0}},
    };
    const std::vector<PopulationSnapshotDriverMutation> mutations = {
        {101, 1, 0, 0.0f},
        {102, 1, 0, 0.0f},
    };

    REQUIRE(CellEvoX::io::writePopulationSnapshot(
        base_output_path / "population_data" / "population_generation_500.bin",
        0.5,
        0,
        records,
        mutations,
        MutationPayloadKind::DriverOnly));

    CellEvoX::core::RunDataEngine data_engine(base_output_path.string());
    data_engine.plotMutationWave();
    data_engine.plotMutationFrequency();

    REQUIRE(fileNonEmpty(base_output_path / "mutation_histograms" /
                         "mutation_wave_histogram_generation_500.png"));
    REQUIRE(fileNonEmpty(base_output_path / "vaf_diagrams" / "vaf_histogram_generation_500.png"));
}
