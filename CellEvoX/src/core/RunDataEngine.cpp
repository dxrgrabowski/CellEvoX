#include "core/RunDataEngine.hpp"

#include <external/matplotlibcpp.h>
#include <spdlog/spdlog.h>
#include <tbb/concurrent_hash_map.h>
#include <tbb/concurrent_unordered_set.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <nlohmann/json.hpp>
#include <random>
#include <regex>
#include <sstream>
#include <string_view>
#include <system_error>
#include <vector>

#include "io/PopulationSnapshotIO.hpp"

namespace plt = matplotlibcpp;

namespace {

namespace fs = std::filesystem;

// Embedded plotting must stay headless: matplotlib may otherwise select a GUI
// backend (e.g. Qt via PySide6) that crashes during Py_Finalize at exit. The
// variable must be set before the interpreter is created by any plt:: call.
[[maybe_unused]] const bool kHeadlessPlottingBackend = [] {
#ifdef _WIN32
  _putenv_s("MPLBACKEND", "Agg");
#else
  setenv("MPLBACKEND", "Agg", 0);
#endif
  return true;
}();

// Fixed-range histogram via pyplot.hist (matplotlibcpp::hist has no range/log).
bool histFixedRange(const std::vector<double>& values,
                    long bins,
                    double range_min,
                    double range_max,
                    bool log_y) {
  matplotlibcpp::detail::_interpreter::get();
  PyObject* yarray = matplotlibcpp::detail::get_array(values);

  PyObject* range_tuple = PyTuple_New(2);
  PyTuple_SetItem(range_tuple, 0, PyFloat_FromDouble(range_min));
  PyTuple_SetItem(range_tuple, 1, PyFloat_FromDouble(range_max));

  PyObject* kwargs = PyDict_New();
  PyDict_SetItemString(kwargs, "bins", PyLong_FromLong(bins));
  PyDict_SetItemString(kwargs, "range", range_tuple);
  Py_DECREF(range_tuple);
  PyDict_SetItemString(kwargs, "log", log_y ? Py_True : Py_False);
  PyDict_SetItemString(kwargs, "color", PyString_FromString("#4c78a8"));
  PyDict_SetItemString(kwargs, "edgecolor", PyString_FromString("white"));
  PyDict_SetItemString(kwargs, "linewidth", PyFloat_FromDouble(0.4));

  PyObject* plot_args = PyTuple_New(1);
  PyTuple_SetItem(plot_args, 0, yarray);

  PyObject* res = PyObject_Call(
      matplotlibcpp::detail::_interpreter::get().s_python_function_hist, plot_args, kwargs);

  Py_DECREF(plot_args);
  Py_DECREF(kwargs);
  if (!res) {
    PyErr_Print();
    return false;
  }
  Py_DECREF(res);
  return true;
}

void subplotInt(long nrows, long ncols, long index) {
  matplotlibcpp::detail::_interpreter::get();
  PyObject* args = PyTuple_New(3);
  PyTuple_SetItem(args, 0, PyLong_FromLong(nrows));
  PyTuple_SetItem(args, 1, PyLong_FromLong(ncols));
  PyTuple_SetItem(args, 2, PyLong_FromLong(index));
  PyObject* res = PyObject_CallObject(
      matplotlibcpp::detail::_interpreter::get().s_python_function_subplot, args);
  Py_DECREF(args);
  if (!res) {
    PyErr_Print();
    throw std::runtime_error("Call to subplot() failed.");
  }
  Py_DECREF(res);
}

void saveVafTwoPanelHistogram(const std::vector<double>& vafs,
                              bool full_vaf,
                              int generation,
                              const std::string& output_png) {
  const char* kind = full_vaf ? "Full VAF" : "Driver VAF";
  const char* xlabel = full_vaf ? "Variant Allele Frequency (VAF)"
                                : "Driver Variant Allele Frequency (VAF)";

  plt::figure_size(1100, 900);

  subplotInt(2, 1, 1);
  histFixedRange(vafs, /*bins=*/100, /*range_min=*/0.0, /*range_max=*/1.0, /*log_y=*/true);
  plt::title(std::string(kind) + " — Generation " + std::to_string(generation) +
             "\n[0, 1], 100 bins (Δ=0.01), log Y");
  plt::xlabel(xlabel);
  plt::ylabel("Frequency (log)");
  plt::xlim(0.0, 1.0);
  plt::grid(true);

  subplotInt(2, 1, 2);
  histFixedRange(vafs, /*bins=*/50, /*range_min=*/0.0, /*range_max=*/0.05, /*log_y=*/true);
  plt::title("Zoom [0, 0.05], 50 bins (Δ=0.001), log Y");
  plt::xlabel(xlabel);
  plt::ylabel("Frequency (log)");
  plt::xlim(0.0, 0.05);
  plt::grid(true);

  plt::tight_layout();
  plt::save(output_png);
  plt::close();
}

constexpr const char* kPopulationCsvHeader =
    "CellID,ParentID,Fitness,MutationCount,Mutations,X,Y,Z,PositionValid,SpatialDimensions\n";

int extractGenerationFromFilename(const fs::path& path) {
  static const std::regex pattern(R"(population_generation_(\d+)\.(csv|bin))");
  std::smatch match;
  const std::string filename = path.filename().string();
  if (std::regex_match(filename, match, pattern)) {
    return std::stoi(match[1].str());
  }
  return -1;
}

std::string formatMutationEffect(float effect) {
  std::ostringstream stream;
  stream << std::setprecision(std::numeric_limits<float>::max_digits10) << effect;
  return stream.str();
}

std::string formatMutationEntry(uint32_t mutation_id, uint8_t mutation_type, float effect,
                                uint16_t slot) {
  return "(" + std::to_string(mutation_id) + "," + std::to_string(mutation_type) + "," +
         formatMutationEffect(effect) + "," + std::to_string(slot) + ")";
}

std::string formatMutationsForCsv(const Cell& cell) {
  std::string mutations_str;
  for (const auto& mutation : cell.mutations) {
    mutations_str += formatMutationEntry(mutation.mutation_id, mutation.mutation_type,
                                         mutation.effect, mutation.slot) +
                     " ";
  }

  if (!mutations_str.empty()) {
    mutations_str.pop_back();
  }

  return mutations_str;
}

bool isDriverMutationType(const std::map<uint8_t, MutationType>& mutation_types, uint8_t mutation_type) {
  const auto it = mutation_types.find(mutation_type);
  return it != mutation_types.end() && it->second.is_driver;
}

std::string formatDriverMutationsForCsv(const Cell& cell,
                                        const std::map<uint8_t, MutationType>& mutation_types) {
  std::string mutations_str;
  for (const auto& mutation : cell.mutations) {
    if (!isDriverMutationType(mutation_types, mutation.mutation_type)) {
      continue;
    }
    mutations_str += formatMutationEntry(mutation.mutation_id, mutation.mutation_type,
                                        mutation.effect, mutation.slot) +
                     " ";
  }

  if (!mutations_str.empty()) {
    mutations_str.pop_back();
  }

  return mutations_str;
}

std::string formatDriverMutationsForCsv(
    const CellEvoX::io::PopulationSnapshotRecord& record,
    const std::vector<CellEvoX::io::PopulationSnapshotDriverMutation>& driver_mutations) {
  if (record.driver_mutation_count == 0) {
    return "";
  }

  const size_t start = record.driver_mutation_offset;
  const size_t end = start + record.driver_mutation_count;
  if (start > driver_mutations.size() || end > driver_mutations.size()) {
    return "";
  }

  std::string mutations_str;
  for (size_t i = start; i < end; ++i) {
    const auto& mutation = driver_mutations[i];
    mutations_str += formatMutationEntry(mutation.mutation_id, mutation.mutation_type,
                                         mutation.effect, mutation.slot) +
                     " ";
  }

  if (!mutations_str.empty()) {
    mutations_str.pop_back();
  }

  return mutations_str;
}

std::string formatSnapshotMutationsForCsv(
    const CellEvoX::io::PopulationSnapshotRecord& record,
    const std::vector<CellEvoX::io::PopulationSnapshotDriverMutation>& mutation_payload) {
  if (record.driver_mutation_count == 0) {
    return "";
  }

  const size_t start = record.driver_mutation_offset;
  const size_t end = start + record.driver_mutation_count;
  if (start > mutation_payload.size() || end > mutation_payload.size()) {
    return "";
  }

  std::string mutations_str;
  for (size_t i = start; i < end; ++i) {
    const auto& mutation = mutation_payload[i];
    mutations_str += formatMutationEntry(mutation.mutation_id, mutation.mutation_type,
                                         mutation.effect, mutation.slot) +
                     " ";
  }

  if (!mutations_str.empty()) {
    mutations_str.pop_back();
  }

  return mutations_str;
}

void writePopulationCsvRow(std::ofstream& file,
                           uint32_t cell_id,
                           uint32_t parent_id,
                           float fitness,
                           uint32_t mutation_count,
                           const std::string& mutations,
                           bool position_valid,
                           float x,
                           float y,
                           float z,
                           uint8_t spatial_dimensions) {
  file << cell_id << "," << parent_id << "," << fitness << "," << mutation_count << ","
       << "\"" << mutations << "\",";
  if (position_valid) {
    file << x << "," << y << "," << z;
  } else {
    file << ",,";
  }
  file << "," << (position_valid ? 1 : 0) << "," << static_cast<int>(spatial_dimensions) << "\n";
}

std::vector<fs::path> collectPopulationBinaryFiles(const std::string& output_dir) {
  std::vector<fs::path> files;
  const fs::path population_dir = fs::path(output_dir) / "population_data";
  std::error_code ec;
  if (!fs::exists(population_dir, ec) || ec) {
    return files;
  }

  for (fs::directory_iterator it(population_dir, ec), end; !ec && it != end; it.increment(ec)) {
    const auto& entry = *it;
    if (!entry.is_regular_file(ec) || ec || entry.path().extension() != ".bin") {
      continue;
    }
    if (extractGenerationFromFilename(entry.path()) >= 0) {
      files.push_back(entry.path());
    }
  }

  std::sort(files.begin(), files.end(), [](const fs::path& lhs, const fs::path& rhs) {
    return extractGenerationFromFilename(lhs) < extractGenerationFromFilename(rhs);
  });
  return files;
}

bool ensureDirectory(const fs::path& path) {
  if (path.empty()) {
    return false;
  }

  std::error_code ec;
  fs::create_directories(path, ec);
  if (ec) {
    spdlog::error("Failed to create directory {}: {}", path.string(), ec.message());
    return false;
  }
  return true;
}

std::string quoteForShell(const std::string& value) {
#ifdef _WIN32
  std::string quoted = "\"";
  for (char c : value) {
    if (c == '"') {
      quoted += "\\\"";
    } else {
      quoted += c;
    }
  }
  quoted += "\"";
  return quoted;
#else
  std::string quoted = "'";
  for (char c : value) {
    if (c == '\'') {
      quoted += "'\\''";
    } else {
      quoted += c;
    }
  }
  quoted += "'";
  return quoted;
#endif
}

std::string buildShellCommand(const std::vector<std::string>& args) {
  std::string command;
  for (const auto& arg : args) {
    if (!command.empty()) {
      command += " ";
    }
    command += quoteForShell(arg);
  }
  return command;
}

int runShellCommand(std::string_view label, const std::vector<std::string>& args) {
  const std::string command = buildShellCommand(args);
  spdlog::info("Running {}: {}", label, command);
  return std::system(command.c_str());
}

fs::path resolvePythonScriptPath(const char* script_name) {
  fs::path script_path = fs::current_path() / "scripts" / script_name;
  if (fs::exists(script_path)) {
    return script_path;
  }

#ifdef CELLEVOX_SCRIPTS_DIR
  script_path = fs::path(CELLEVOX_SCRIPTS_DIR) / script_name;
  if (fs::exists(script_path)) {
    return script_path;
  }
#endif

  script_path = fs::path(__FILE__).parent_path().parent_path() / "scripts" / script_name;
  if (fs::exists(script_path)) {
    return script_path;
  }

  return fs::current_path() / "../scripts" / script_name;
}

std::string resolvePythonCommand() {
  if (const char* env_python = std::getenv("CELLEVOX_PYTHON"); env_python != nullptr && *env_python != '\0') {
    return env_python;
  }

#ifdef CELLEVOX_PYTHON_EXECUTABLE
  if (fs::path compiled_python = CELLEVOX_PYTHON_EXECUTABLE; fs::exists(compiled_python)) {
    return compiled_python.string();
  }
#endif

#ifdef _WIN32
  return "python";
#else
  return "python3";
#endif
}

// Replays the exact tau accumulation performed by the simulation engines so the
// horizon used to validate run metadata matches the arithmetic that produced the
// terminal tau.  Accumulating step by step in double drifts from `steps * tau_step`
// through rounding, so comparing against a freshly multiplied horizon would reject
// runs that completed successfully.
double accumulateEngineTau(const SimulationConfig& config) {
  double tau = 0.0;
  for (size_t i = 0; i < config.steps; ++i) {
    tau += config.tau_step;
  }
  return tau;
}

}  // namespace

namespace CellEvoX::core {

RunDataEngine::RunDataEngine(std::shared_ptr<SimulationConfig> config,
                             std::shared_ptr<ecs::Run> run,
                             const std::string& config_file_path,
                             double generation_step)
    : generation_step(generation_step),
      config(config),
      run(run),
      config_file_path(config_file_path) {
  prepareOutputDir();
}

RunDataEngine::RunDataEngine(const std::string& analyze_directory)
    : generation_step(0.0),
      config(nullptr),
      run(nullptr),
      config_file_path("") {
  output_dir = analyze_directory;
  if (!output_dir.empty() && output_dir.back() != '/') {
    output_dir += '/';
  }      
}

void RunDataEngine::setRun(std::shared_ptr<ecs::Run> r) {
    this->run = r;
}

void RunDataEngine::prepareOutputDir() {
  auto now = std::chrono::system_clock::now();
  auto in_time_t = std::chrono::system_clock::to_time_t(now);
  std::stringstream ss;
  ss << std::put_time(std::localtime(&in_time_t), "%Y-%m-%d_%H-%M-%S");
  std::string timestamp = ss.str();

  std::filesystem::path base_path = config->output_path;
  std::filesystem::path timestamped_path = base_path / timestamp;

  output_dir = timestamped_path.string();
  config->output_path = output_dir;

  std::error_code output_exists_error;
  const bool output_exists = std::filesystem::exists(output_dir, output_exists_error);
  if (output_exists_error) {
    spdlog::error("Failed to inspect output directory {}: {}",
                  output_dir,
                  output_exists_error.message());
    return;
  }

  if (!output_exists && output_dir != "") {
    if (!ensureDirectory(output_dir)) {
      return;
    }
    // Create subdirectories
    std::vector<std::string> subdirs = {"vaf_diagrams",      "mutation_histograms",
                                        "population_data",   "general_plots",
                                        "muller_plots",      "phylogeny",
                                        "statistics"};
    for (const auto& subdir : subdirs) {
      if (!ensureDirectory(std::filesystem::path(output_dir) / subdir)) {
        return;
      }
    }
  }
  output_dir += "/";

  // Copy config file if it exists
  if (!config_file_path.empty() && std::filesystem::exists(config_file_path)) {
    try {
      std::filesystem::copy(config_file_path, timestamped_path / "config.json",
                            std::filesystem::copy_options::overwrite_existing);
      spdlog::info("Copied config file to: {}", (timestamped_path / "config.json").string());
    } catch (const std::filesystem::filesystem_error& e) {
      spdlog::error("Failed to copy config file: {}", e.what());
    }
  }
}
void RunDataEngine::exportToCSV() {
  exportRunMetadata();

  // Export Generational Statistics
  {
    std::string statFilename = output_dir + "statistics/generational_statistics.csv";
    std::ofstream file(statFilename);
    if (!file.is_open()) {
      std::cerr << "Cannot open file: " << statFilename << std::endl;
    } else {
      // Write header row with all fields
      file << "Generation,TotalLivingCells,MeanFitness,FitnessVariance,"
              "FitnessThirdCentralMoment,FitnessFourthCentralMoment,"
              "MeanMutations,MutationsVariance,"
              "MutationsThirdCentralMoment,MutationsFourthCentralMoment\n";

      // Write data rows
      for (size_t generation = 0; generation < run->generational_stat_report.size(); ++generation) {
        const auto& stat = run->generational_stat_report[generation];
        file << stat.tau << "," << stat.total_living_cells << "," << stat.mean_fitness << ","
             << stat.fitness_variance << "," << stat.fitness_third_central_moment << ","
             << stat.fitness_fourth_central_moment << "," << stat.mean_mutations << ","
             << stat.mutations_variance << "," << stat.mutations_third_central_moment << ","
             << stat.mutations_fourth_central_moment << "\n";
      }

      file.close();
      std::cout << "Generational stats exported to: " << statFilename << std::endl;
    }
  }

  exportPopulationSnapshotsToCSV();

  {
    std::string phylogeneticFilename = output_dir + "phylogeny/phylogenetic_tree.csv";
    std::ofstream file(phylogeneticFilename);

    if (!file.is_open()) {
      std::cerr << "Cannot open file: " << phylogeneticFilename << std::endl;
      return;
    }

    file << "NodeID,ParentID,ChildSum,DeathTime\n";

    for (const auto& [node_id, node_data] : run->phylogenetic_tree) {
      file << node_id << "," << node_data.parent_id << "," << node_data.child_sum << ","
           << node_data.death_time << "\n";
    }

    file.close();
  }
}

void RunDataEngine::exportRunMetadata() const {
  if (!run || !config) {
    return;
  }

  const double configured_horizon = static_cast<double>(config->steps) * config->tau_step;
  // Validate against the horizon the engine actually accumulated: comparing a
  // float-stepped terminal tau (or a long double-stepped one) against a freshly
  // multiplied double horizon rejects runs that completed successfully.
  const double engine_horizon = accumulateEngineTau(*config);
  const size_t terminal_population = run->cells.size();
  const double tolerance = std::max(1e-9, std::abs(engine_horizon) * 1e-12);
  bool termination_verified = false;

  switch (run->termination_reason) {
    case ecs::TerminationReason::PlannedHorizon:
      termination_verified = run->tau + tolerance >= engine_horizon &&
                             (config->max_population_cutoff == 0 ||
                              terminal_population < config->max_population_cutoff);
      break;
    case ecs::TerminationReason::PopulationCutoff:
      termination_verified = config->max_population_cutoff > 0 &&
                             terminal_population >= config->max_population_cutoff &&
                             run->tau <= engine_horizon + tolerance;
      break;
    case ecs::TerminationReason::ShutdownRequested:
      termination_verified = run->tau <= engine_horizon + tolerance;
      break;
  }

  if (!termination_verified) {
    throw std::runtime_error("Run termination metadata is inconsistent with the terminal state");
  }

  const nlohmann::json metadata = {
      {"schema_version", 1},
      {"termination_reason", ecs::terminationReasonName(run->termination_reason)},
      {"termination_verified", true},
      {"terminal_time", run->tau},
      {"terminal_population", terminal_population},
      {"configured_horizon", configured_horizon},
      {"population_cutoff", config->max_population_cutoff},
  };

  const std::filesystem::path metadata_path =
      std::filesystem::path(output_dir) / "run_metadata.json";
  std::ofstream file(metadata_path);
  if (!file.is_open()) {
    throw std::runtime_error("Cannot write run metadata: " + metadata_path.string());
  }
  file << metadata.dump(2) << '\n';
}

void RunDataEngine::exportPopulationSnapshotsToCSV() {
  if (run && !run->generational_popul_report.empty()) {
    const bool full_payload = config && config->full_mutation_payload;
    for (const auto& [generation, cell_map] : run->generational_popul_report) {
      const std::string populFilename =
          output_dir + "population_data/population_generation_" + std::to_string(generation) + ".csv";
      std::ofstream file(populFilename);
      if (!file.is_open()) {
        std::cerr << "Cannot open file: " << populFilename << std::endl;
        continue;
      }

      file << kPopulationCsvHeader;
      for (const auto& [cell_id, cell_data] : cell_map) {
        writePopulationCsvRow(
            file,
            cell_id,
            cell_data.parent_id,
            cell_data.fitness,
            static_cast<uint32_t>(
                std::min<size_t>(cell_data.mutations.size(), std::numeric_limits<uint32_t>::max())),
            full_payload ? formatMutationsForCsv(cell_data)
                         : formatDriverMutationsForCsv(cell_data, run->mutation_id_to_type),
            false,
            0.0f,
            0.0f,
            0.0f,
            0);
      }

      std::cout << "Population data exported to: " << populFilename << std::endl;
    }
    return;
  }

  for (const auto& path : collectPopulationBinaryFiles(output_dir)) {
    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutation_payload;
    if (!CellEvoX::io::readPopulationSnapshot(path, header, records, mutation_payload)) {
      spdlog::error("Failed to read population snapshot file: {}", path.string());
      continue;
    }

    const int generation = extractGenerationFromFilename(path);
    const std::string csv_filename =
        (path.parent_path() / ("population_generation_" + std::to_string(generation) + ".csv")).string();
    std::ofstream file(csv_filename);
    if (!file.is_open()) {
      std::cerr << "Cannot open file: " << csv_filename << std::endl;
      continue;
    }

    file << kPopulationCsvHeader;
    for (const auto& record : records) {
      writePopulationCsvRow(file,
                            record.id,
                            record.parent_id,
                            record.fitness,
                            record.mutations_count,
                            CellEvoX::io::hasFullMutationPayload(header)
                                ? formatSnapshotMutationsForCsv(record, mutation_payload)
                                : formatDriverMutationsForCsv(record, mutation_payload),
                            record.position_valid != 0,
                            record.x,
                            record.y,
                            record.z,
                            header.spatial_dimensions);
    }

    std::cout << "Population data exported to: " << csv_filename << std::endl;
  }
}
std::vector<StatSnapshot> RunDataEngine::loadGenerationalStatsFromCsv() const {
  std::vector<StatSnapshot> stats;
  const std::string csv_path = output_dir + "statistics/generational_statistics.csv";
  std::ifstream file(csv_path);
  if (!file.is_open()) {
    spdlog::warn("Could not open {} to reconstruct generational statistics.", csv_path);
    return stats;
  }

  std::string line;
  bool skipped_header = false;
  size_t line_number = 0;
  while (std::getline(file, line)) {
    ++line_number;
    if (!skipped_header) {
      skipped_header = true;
      continue;
    }
    if (line.empty()) {
      continue;
    }

    std::vector<std::string> fields;
    std::stringstream line_stream(line);
    std::string field;
    while (std::getline(line_stream, field, ',')) {
      fields.push_back(field);
    }

    if (fields.size() < 10) {
      spdlog::warn("Skipping malformed row {} in {}: expected 10 fields, found {}.", line_number,
                   csv_path, fields.size());
      continue;
    }

    try {
      StatSnapshot snapshot{};
      snapshot.tau = std::stod(fields[0]);
      snapshot.total_living_cells = static_cast<size_t>(std::stoull(fields[1]));
      snapshot.mean_fitness = std::stod(fields[2]);
      snapshot.fitness_variance = std::stod(fields[3]);
      snapshot.fitness_third_central_moment = std::stod(fields[4]);
      snapshot.fitness_fourth_central_moment = std::stod(fields[5]);
      snapshot.mean_mutations = std::stod(fields[6]);
      snapshot.mutations_variance = std::stod(fields[7]);
      snapshot.mutations_third_central_moment = std::stod(fields[8]);
      snapshot.mutations_fourth_central_moment = std::stod(fields[9]);
      stats.push_back(snapshot);
    } catch (const std::exception& e) {
      spdlog::warn("Skipping unparsable row {} in {}: {}", line_number, csv_path, e.what());
    }
  }

  return stats;
}

std::vector<StatSnapshot> RunDataEngine::resolveGenerationalStats() const {
  if (run && !run->generational_stat_report.empty()) {
    return run->generational_stat_report;
  }
  return loadGenerationalStatsFromCsv();
}

void RunDataEngine::plotLivingCellsOverGenerations() {
  const std::vector<StatSnapshot> stats = resolveGenerationalStats();
  if (stats.empty()) {
    spdlog::warn(
        "No generational statistics available (live run empty and no readable "
        "statistics/generational_statistics.csv); skipping living-cells plot.");
    return;
  }

  std::vector<double> generations;
  std::vector<size_t> living_cells;

  for (const auto& snapshot : stats) {
    generations.push_back(snapshot.tau);
    living_cells.push_back(snapshot.total_living_cells);
  }

  plt::figure_size(800, 600);
  plt::plot(generations, living_cells, "g-");
  plt::xlabel("Generation");
  plt::ylabel("Total Living Cells");
  plt::title("Number of Living Cells Over Generations");
  plt::grid(true);  // Dodaj siatkę
  plt::save(output_dir + "general_plots/living_cells_over_generations.png");
  plt::close();
}
void RunDataEngine::plotFitnessStatistics() {
  const std::vector<StatSnapshot> stats = resolveGenerationalStats();
  if (stats.empty()) {
    spdlog::warn(
        "No generational statistics available (live run empty and no readable "
        "statistics/generational_statistics.csv); skipping fitness statistics plots.");
    return;
  }

  std::vector<double> generations;
  std::vector<double> mean_fitness;
  std::vector<double> fitness_variance;
  std::vector<double> fitness_third_central_moment;
  std::vector<double> fitness_fourth_central_moment;

  for (const auto& snapshot : stats) {
    generations.push_back(snapshot.tau);
    mean_fitness.push_back(snapshot.mean_fitness);
    fitness_variance.push_back(snapshot.fitness_variance);
    fitness_third_central_moment.push_back(snapshot.fitness_third_central_moment);
    fitness_fourth_central_moment.push_back(snapshot.fitness_fourth_central_moment);
  }

  plt::figure_size(800, 600);
  plt::plot(generations, mean_fitness, {{"label", "Mean Fitness (χs(t))"}});
  plt::xlabel("Generation");
  plt::ylabel("Mean Fitness");
  plt::title("Mean Fitness Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/mean_fitness_over_generations.png");
  plt::close();

  plt::figure_size(800, 600);
  plt::plot(generations, fitness_variance, {{"label", "Fitness Variance (σs²(t))"}});
  plt::xlabel("Generation");
  plt::ylabel("Fitness Variance");
  plt::title("Fitness Variance Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/fitness_variance_over_generations.png");
  plt::close();

  plt::figure_size(800, 600);
  plt::plot(generations, fitness_third_central_moment, {{"label", "Fitness Third Central Moment"}});
  plt::xlabel("Generation");
  plt::ylabel("Third Central Moment");
  plt::title("Fitness Third Central Moment Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/fitness_third_central_moment_over_generations.png");
  plt::close();

  plt::figure_size(800, 600);
  plt::plot(generations, fitness_fourth_central_moment, {{"label", "Fitness Fourth Central Moment"}});
  plt::xlabel("Generation");
  plt::ylabel("Fourth Central Moment");
  plt::title("Fitness Fourth Central Moment Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/fitness_fourth_central_moment_over_generations.png");
  plt::close();
}

void RunDataEngine::plotMutationsStatistics() {
  const std::vector<StatSnapshot> stats = resolveGenerationalStats();
  if (stats.empty()) {
    spdlog::warn(
        "No generational statistics available (live run empty and no readable "
        "statistics/generational_statistics.csv); skipping mutation statistics plots.");
    return;
  }

  std::vector<double> generations;
  std::vector<double> mean_mutations;
  std::vector<double> mutations_variance;
  std::vector<double> mutations_third_central_moment;
  std::vector<double> mutations_fourth_central_moment;

  for (const auto& snapshot : stats) {
    generations.push_back(snapshot.tau);
    mean_mutations.push_back(snapshot.mean_mutations);
    mutations_variance.push_back(snapshot.mutations_variance);
    mutations_third_central_moment.push_back(snapshot.mutations_third_central_moment);
    mutations_fourth_central_moment.push_back(snapshot.mutations_fourth_central_moment);
  }

  plt::figure_size(800, 600);
  plt::plot(generations, mean_mutations, {{"label", "Mean Mutations (χs(t))"}});
  plt::xlabel("Generation");
  plt::ylabel("Mean Mutations");
  plt::title("Mean Mutations Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/mean_mutations_over_generations.png");
  plt::close();

  plt::figure_size(800, 600);
  plt::plot(generations, mutations_variance, {{"label", "Mutations Variance (σs²(t))"}});
  plt::xlabel("Generation");
  plt::ylabel("Mutations Variance");
  plt::title("Mutations Variance Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/mutations_variance_over_generations.png");
  plt::close();

  // Plot Mutations Third Central Moment
  plt::figure_size(800, 600);
  plt::plot(generations, mutations_third_central_moment,
            {{"label", "Mutation Count Third Central Moment"}});
  plt::xlabel("Generation");
  plt::ylabel("Third Central Moment");
  plt::title("Mutation Count Third Central Moment Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/mutations_third_central_moment_over_generations.png");
  plt::close();

  // Plot Mutations Fourth Central Moment
  plt::figure_size(800, 600);
  plt::plot(generations, mutations_fourth_central_moment,
            {{"label", "Mutation Count Fourth Central Moment"}});
  plt::xlabel("Generation");
  plt::ylabel("Fourth Central Moment");
  plt::title("Mutation Count Fourth Central Moment Over Generations");
  plt::legend();
  plt::grid(true);
  plt::save(output_dir + "general_plots/mutations_fourth_central_moment_over_generations.png");
  plt::close();
}

void RunDataEngine::plotMutationWave() {
  if (run && !run->generational_popul_report.empty()) {
    for (const auto& [generation, cells] : run->generational_popul_report) {
      std::map<size_t, size_t> mutation_counts;  // <number of mutations, number of cells>

      for (const auto& cell : cells) {
        size_t num_mutations = cell.second.mutations.size();
        mutation_counts[num_mutations]++;
      }

      std::vector<size_t> mutation_bins;
      std::vector<size_t> cell_counts;

      for (const auto& [mutations, count] : mutation_counts) {
        mutation_bins.push_back(mutations);
        cell_counts.push_back(count);
      }

      plt::figure_size(1000, 600);
      plt::bar(mutation_bins, cell_counts, "green");
      plt::xlabel("Number of Mutations");
      plt::ylabel("Number of Cells");
      plt::title("Mutation Wave: Distribution of Mutation Counts (Generation " +
                 std::to_string(generation) + ")");
      plt::grid(true);
      plt::save(output_dir + "mutation_histograms/mutation_wave_histogram_generation_" +
                std::to_string(generation) + ".png");
      plt::close();
    }
    return;
  }

  for (const auto& path : collectPopulationBinaryFiles(output_dir)) {
    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutation_payload;
    if (!CellEvoX::io::readPopulationSnapshot(path, header, records, mutation_payload)) {
      spdlog::error("Failed to read population snapshot file: {}", path.string());
      continue;
    }

    const int generation = extractGenerationFromFilename(path);
    std::map<size_t, size_t> mutation_counts;  // <number of mutations, number of cells>

    for (const auto& record : records) {
      mutation_counts[record.mutations_count]++;
    }

    std::vector<size_t> mutation_bins;
    std::vector<size_t> cell_counts;

    for (const auto& [mutations, count] : mutation_counts) {
      mutation_bins.push_back(mutations);
      cell_counts.push_back(count);
    }

    plt::figure_size(1000, 600);
    plt::bar(mutation_bins, cell_counts, "green");
    plt::xlabel("Number of Mutations");
    plt::ylabel("Number of Cells");
    plt::title("Mutation Wave: Distribution of Mutation Counts (Generation " +
               std::to_string(generation) + ")");
    plt::grid(true);
    plt::save(output_dir + "mutation_histograms/mutation_wave_histogram_generation_" +
              std::to_string(generation) + ".png");
    plt::close();
  }
}

void RunDataEngine::plotMutationFrequency() {
  if (run && !run->generational_popul_report.empty()) {
    const bool full_vaf = config && config->full_mutation_payload;
    for (const auto& [generation, cells] : run->generational_popul_report) {
      std::map<std::pair<uint32_t, uint16_t>, uint32_t> mutation_counts;
      uint32_t total_cells = 0;

      for (const auto& item : cells) {
        const Cell& cell = item.second;
        ++total_cells;

        // One count per distinct allele (mutation_id, slot) in this cell. A
        // small sorted vector avoids building a tree for every cell.
        std::vector<std::pair<uint32_t, uint16_t>> alleles;
        alleles.reserve(cell.mutations.size());
        for (const auto& mutation : cell.mutations) {
          if (!full_vaf &&
              !isDriverMutationType(run->mutation_id_to_type, mutation.mutation_type)) {
            continue;
          }
          alleles.emplace_back(mutation.mutation_id, mutation.slot);
        }
        std::sort(alleles.begin(), alleles.end());
        alleles.erase(std::unique(alleles.begin(), alleles.end()), alleles.end());
        for (const auto& allele : alleles) {
          mutation_counts[allele]++;
        }
      }

      std::vector<double> vafs;
      for (const auto& [allele, count] : mutation_counts) {
        double vaf = static_cast<double>(count) / total_cells;
        vafs.push_back(vaf);
      }

      if (vafs.empty()) {
        continue;
      }

      saveVafTwoPanelHistogram(
          vafs,
          full_vaf,
          static_cast<int>(generation),
          output_dir + "vaf_diagrams/vaf_histogram_generation_" + std::to_string(generation) +
              ".png");
    }
    return;
  }

  for (const auto& path : collectPopulationBinaryFiles(output_dir)) {
    CellEvoX::io::PopulationSnapshotFileHeader header{};
    std::vector<CellEvoX::io::PopulationSnapshotRecord> records;
    std::vector<CellEvoX::io::PopulationSnapshotDriverMutation> mutation_payload;
    if (!CellEvoX::io::readPopulationSnapshot(path, header, records, mutation_payload)) {
      spdlog::error("Failed to read population snapshot file: {}", path.string());
      continue;
    }

    if (!CellEvoX::io::hasAnyMutationPayload(header)) {
      continue;
    }
    const bool full_vaf = CellEvoX::io::hasFullMutationPayload(header);

    std::map<std::pair<uint32_t, uint16_t>, uint32_t> mutation_counts;
    const uint32_t total_cells = static_cast<uint32_t>(records.size());
    if (total_cells == 0) {
      continue;
    }

    for (const auto& record : records) {
      const size_t start = record.driver_mutation_offset;
      const size_t end = start + record.driver_mutation_count;
      if (start > mutation_payload.size() || end > mutation_payload.size()) {
        continue;
      }
      std::vector<std::pair<uint32_t, uint16_t>> alleles;
      alleles.reserve(static_cast<size_t>(end - start));
      for (size_t i = start; i < end; ++i) {
        alleles.emplace_back(mutation_payload[i].mutation_id, mutation_payload[i].slot);
      }
      std::sort(alleles.begin(), alleles.end());
      alleles.erase(std::unique(alleles.begin(), alleles.end()), alleles.end());
      for (const auto& allele : alleles) {
        mutation_counts[allele]++;
      }
    }

    std::vector<double> vafs;
    for (const auto& [allele, count] : mutation_counts) {
      double vaf = static_cast<double>(count) / total_cells;
      vafs.push_back(vaf);
    }

    if (vafs.empty()) {
      continue;
    }

    const int generation = extractGenerationFromFilename(path);
    saveVafTwoPanelHistogram(
        vafs,
        full_vaf,
        generation,
        output_dir + "vaf_diagrams/vaf_histogram_generation_" + std::to_string(generation) +
            ".png");
  }
}

void RunDataEngine::exportPhylogeneticTreeToGEXF(const std::string& filename) {
  std::string output_file = output_dir + "phylogeny/" + filename;
  std::ofstream file(output_file);

  if (!file.is_open()) {
    std::cerr << "Nie można otworzyć pliku: " << output_file << std::endl;
    return;
  }

  file << R"(<?xml version="1.0" encoding="UTF-8"?>)" << "\n";
  file << R"(<gexf xmlns="http://www.gexf.net/1.3" version="1.3">)" << "\n";
  file << R"(<graph mode="static" defaultedgetype="directed">)" << "\n";

  file << R"(<attributes class="node">)" << "\n";
  file << R"(<attribute id="0" title="status" type="string"/>)" << "\n";
  file << R"(<attribute id="2" title="parent_id" type="integer"/>)" << "\n";
  file << R"(<attribute id="3" title="child_sum" type="integer"/>)" << "\n";
  file << R"(</attributes>)" << "\n";

  file << R"(<nodes>)" << "\n";
  for (const auto& [node_id, node_data] : run->phylogenetic_tree) {
    CellMap::const_accessor cell_accessor;
    bool is_alive = run->cells.find(cell_accessor, node_id);
    std::string status = is_alive ? "ALIVE" : "DEAD";

    file << R"(<node id=")" << node_id << R"(" label="Node )" << node_id << R"(">)" << "\n";
    file << R"(<attvalues>)" << "\n";
    file << R"(<attvalue for="0" value=")" << status << R"("/>)" << "\n";
    file << R"(<attvalue for="2" value=")" << node_data.parent_id << R"("/>)" << "\n";
    file << R"(<attvalue for="3" value=")" << node_data.child_sum << R"("/>)" << "\n";
    file << R"(</attvalues>)" << "\n";
    file << R"(</node>)" << "\n";
  }
  file << R"(</nodes>)" << "\n";

  file << R"(<edges>)" << "\n";
  uint32_t edge_id = 0;
  for (const auto& [node_id, node_data] : run->phylogenetic_tree) {
    if (node_data.parent_id != 0) {
      file << R"(<edge id=")" << edge_id++ << R"(" source=")" << node_data.parent_id
           << R"(" target=")" << node_id << R"("/>)" << "\n";
    } else if (node_id != 0) {
      file << R"(<edge id=")" << edge_id++ << R"(" source=")" << 0 << R"(" target=")" << node_id
           << R"("/>)" << "\n";
    }
  }
  file << R"(</edges>)" << "\n";

  file << R"(</graph>)" << "\n";
  file << R"(</gexf>)" << "\n";

  file.close();
  std::cout << "Graf zapisany do pliku: " << output_file << std::endl;
}

void RunDataEngine::exportGenealogyToGexf(size_t num_cells_to_trace, const std::string& filename) {
  if (!run || run->cells.empty() || num_cells_to_trace == 0) {
    spdlog::warn("Skipping genealogy export: no cells available to trace");
    return;
  }

  tbb::concurrent_vector<uint32_t> selected_cells;
  tbb::concurrent_unordered_set<uint32_t> visited_nodes;
  tbb::concurrent_vector<std::pair<uint32_t, uint32_t>> edges;
  tbb::concurrent_hash_map<uint32_t, std::pair<std::string, double>> node_attributes;

  std::vector<uint32_t> cell_ids;
  for (auto it = run->cells.begin(); it != run->cells.end(); ++it) {
    cell_ids.push_back(it->first);
  }

  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<size_t> dis(0, cell_ids.size() - 1);

  for (size_t i = 0; i < num_cells_to_trace; ++i) {
    const size_t idx = dis(gen);
    selected_cells.push_back(cell_ids[idx]);
  }

  tbb::parallel_for(size_t(0), selected_cells.size(), [&](size_t i) {
    uint32_t current_id = selected_cells[i];
    while (current_id != 0) {
      uint32_t parent_id = 0;

      {
        CellMap::const_accessor cell_accessor;
        if (run->cells.find(cell_accessor, current_id)) {
          parent_id = cell_accessor->second.parent_id;

          tbb::concurrent_hash_map<uint32_t, std::pair<std::string, double>>::accessor
              attr_accessor;
          if (node_attributes.insert(attr_accessor, current_id)) {
            attr_accessor->second = {"alive", 0.0};
          }
        } else {
          Graveyard::const_accessor grave_accessor;
          if (run->cells_graveyard.find(grave_accessor, current_id)) {
            parent_id = grave_accessor->second.first;

            tbb::concurrent_hash_map<uint32_t, std::pair<std::string, double>>::accessor
                attr_accessor;
            if (node_attributes.insert(attr_accessor, current_id)) {
              attr_accessor->second = {"dead", grave_accessor->second.second};
            }
          }
        }
      }

      if (parent_id != 0) {
        edges.emplace_back(parent_id, current_id);
        visited_nodes.insert(current_id);
        visited_nodes.insert(parent_id);
      }

      current_id = parent_id;
    }
  });

  std::ofstream gexf_file(output_dir + "phylogeny/" + filename);
  if (!gexf_file.is_open()) {
    return;
  }

  gexf_file << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n";
  gexf_file << "<gexf xmlns=\"http://www.gexf.net/1.3\" version=\"1.3\">\n";
  gexf_file << "  <graph mode=\"static\" defaultedgetype=\"directed\">\n";
  gexf_file << "    <attributes class=\"node\">\n";
  gexf_file << "      <attribute id=\"0\" title=\"status\" type=\"string\"/>\n";
  gexf_file << "      <attribute id=\"1\" title=\"death_time\" type=\"double\"/>\n";
  gexf_file << "    </attributes>\n";
  gexf_file << "    <nodes>\n";
  for (const auto& node : visited_nodes) {
    std::string status = "unknown";
    double death_time = -1.0;

    tbb::concurrent_hash_map<uint32_t, std::pair<std::string, double>>::const_accessor
        attr_accessor;
    if (node_attributes.find(attr_accessor, node)) {
      status = attr_accessor->second.first;
      death_time = attr_accessor->second.second;
    }

    gexf_file << "      <node id=\"" << node << "\" label=\"Cell " << node << "\">\n";
    gexf_file << "        <attvalues>\n";
    gexf_file << "          <attvalue for=\"0\" value=\"" << status << "\"/>\n";
    gexf_file << "          <attvalue for=\"1\" value=\"" << death_time << "\"/>\n";
    gexf_file << "        </attvalues>\n";
    gexf_file << "      </node>\n";
  }
  gexf_file << "    </nodes>\n";
  gexf_file << "    <edges>\n";
  size_t edge_id = 0;
  for (const auto& edge : edges) {
    gexf_file << "      <edge id=\"" << edge_id++ << "\" source=\"" << edge.first << "\" target=\""
              << edge.second << "\"/>\n";
  }
  gexf_file << "    </edges>\n";
  gexf_file << "  </graph>\n";
  gexf_file << "</gexf>\n";
}

void RunDataEngine::plotMullerDiagram() {
  spdlog::info("Generating Müller diagram...");
  
  const fs::path script_path = resolvePythonScriptPath("plot_muller.py");

  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("Müller plot script not found at any locations, last tried: {}", script_path.string());
    return;
  }
  
  const std::string python_cmd = resolvePythonCommand();
  const int result_rel = runShellCommand(
      "relative Muller plot",
      {python_cmd,
       script_path.string(),
       "--input",
       output_dir,
       "--output",
       output_dir + "muller_plots/muller_plot.png"});
  
  if (result_rel == 0) {
    spdlog::info("Relative Müller plot saved to: {}muller_plot.png", output_dir);
  } else {
    spdlog::warn("Relative Müller plot generation failed with code: {}", result_rel);
  }

  const int result_abs = runShellCommand(
      "absolute Muller plot",
      {python_cmd,
       script_path.string(),
       "--input",
       output_dir,
       "--output",
       output_dir + "muller_plots/muller_plot_absolute.png",
       "--absolute"});
  
  if (result_abs == 0) {
    spdlog::info("Absolute Müller plot saved to: {}muller_plot_absolute.png", output_dir);
  } else {
    spdlog::warn("Absolute Müller plot generation failed with code: {}", result_abs);
  }
}

void RunDataEngine::plotClonePhylogenyTree() {
  spdlog::info("Generating Clone Phylogeny Tree...");
  
  const fs::path script_path = resolvePythonScriptPath("plot_phylogeny.py");
  
  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("Phylogeny plot script not found at any locations, last tried: {}", script_path.string());
    return;
  }
  
  const std::string python_cmd = resolvePythonCommand();
  
  uint32_t num_cells = 100;
  if (config) {
    num_cells = config->phylogeny_num_cells_sampling;
  }

  const int result_clone = runShellCommand(
      "clone phylogeny plot",
      {python_cmd,
       script_path.string(),
       "--input",
       output_dir,
       "--output",
       output_dir + "phylogeny/clone_tree.png"});
  
  if (result_clone == 0) {
    spdlog::info("Clone Phylogeny Tree saved to: {}phylogeny/clone_tree.png", output_dir);
  } else {
    spdlog::warn("Clone Phylogeny Tree generation failed with code: {}", result_clone);
  }

  const int result_cell = runShellCommand(
      "cell phylogeny plot",
      {python_cmd, script_path.string(), "--input", output_dir, "--cells", std::to_string(num_cells)});
  
  if (result_cell == 0) {
    spdlog::info("Cell Phylogeny Tree (n={}) saved to: {}phylogeny/", num_cells, output_dir);
  } else {
    spdlog::warn("Cell Phylogeny Tree generation failed with code: {}", result_cell);
  }
}

void RunDataEngine::plotCloneCounts() {
  spdlog::info("Generating Clone Counts over time chart...");
  
  const fs::path script_path = resolvePythonScriptPath("plot_clone_counts.py");
  
  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("Clone counts script not found at any locations, last tried: {}", script_path.string());
    return;
  }
  
  const std::string python_cmd = resolvePythonCommand();
  const int result =
      runShellCommand("clone counts plot", {python_cmd, script_path.string(), "--input", output_dir});
  
  if (result == 0) {
    spdlog::info("Clone counts chart saved to clones/ subdirectory.");
  } else {
    spdlog::warn("Clone counts chart generation failed with code: {}", result);
  }
}

void RunDataEngine::plotCloneLifespans() {
  spdlog::info("Generating Clone Lifespans Histogram Plot...");
  
  const fs::path script_path = resolvePythonScriptPath("plot_clone_lifespans.py");
  
  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("Clone lifespans script not found at any locations, last tried: {}", script_path.string());
    return;
  }
  
  const std::string python_cmd = resolvePythonCommand();
  const int result = runShellCommand(
      "clone lifespans plot", {python_cmd, script_path.string(), "--input", output_dir});
  
  if (result == 0) {
    spdlog::info("Clone lifespans charts saved to clones/ subdirectory.");
  } else {
    spdlog::warn("Clone lifespans chart generation failed with code: {}", result);
  }
}

void RunDataEngine::plotCloneGrowthAnimation() {
  spdlog::info("Generating animated 2D clone growth visualization...");

  std::filesystem::path script_path = resolvePythonScriptPath("animate_clone_growth_2d.py");
  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("2D clone growth script not found at any locations, last tried: {}",
                 script_path.string());
    return;
  }

  const std::string python_cmd = resolvePythonCommand();
  const int result = runShellCommand(
      "2D clone growth animation",
      {python_cmd,
       script_path.string(),
       "--input",
       output_dir,
       "--output",
       output_dir + "visualizations/clone_growth_2d.mp4"});
  if (result == 0) {
    spdlog::info("2D clone growth animation saved to: {}visualizations/clone_growth_2d.mp4",
                 output_dir);
  } else {
    spdlog::warn("2D clone growth animation failed with code: {}", result);
  }
}

void RunDataEngine::plotTumorReplay3D() {
  spdlog::info("Generating 3D tumor replay...");

  std::filesystem::path script_path = resolvePythonScriptPath("visualize_tumor_3d.py");
  if (!std::filesystem::exists(script_path)) {
    spdlog::warn("3D tumor replay script not found at any locations, last tried: {}",
                 script_path.string());
    return;
  }

  const std::string python_cmd = resolvePythonCommand();
  const int result = runShellCommand(
      "3D tumor replay",
      {python_cmd,
       script_path.string(),
       "--input",
       output_dir,
       "--output",
       output_dir + "visualizations/tumor_growth_3d.mp4",
       "--fps",
       "30",
       "--max-frames",
       "250",
       "--pulse-frames",
       "2"});
  if (result == 0) {
    spdlog::info("3D tumor replay saved to: {}visualizations/tumor_growth_3d.mp4", output_dir);
  } else {
    spdlog::warn("3D tumor replay failed with code: {}", result);
  }
}

}  // namespace CellEvoX::core
