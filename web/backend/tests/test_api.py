"""API contract tests for the FastAPI bridge.

The runner and parser globals are replaced with fixtures rooted at `tmp_path` so
no real binary is executed and no repository-wide scan happens.
"""

from __future__ import annotations

import json
import re
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

import main
from results_parser import ResultsParser
from runner import SimulationRunner


@pytest.fixture
def client(tmp_path, monkeypatch):
    monkeypatch.setattr(main, "results_parser", ResultsParser(repo_root=tmp_path))
    monkeypatch.setattr(main, "runner", SimulationRunner(repo_root=tmp_path))
    return TestClient(main.app)


def test_config_schema_exposes_only_supported_modes(client):
    response = client.get("/api/config/schema")

    assert response.status_code == 200
    modes = response.json()["core"]["simulation_mode"]["values"]
    assert modes == ["stochastic", "spatial_3d_capacity"]


def test_config_key_allowlists_match_cpp_parser():
    repo_root = Path(__file__).resolve().parents[3]
    header = (repo_root / "CellEvoX/include/utils/SimulationConfig.hpp").read_text(encoding="utf-8")

    for cpp_name, python_keys in (
        ("config_keys", main._SIMULATION_CONFIG_KEYS),
        ("mutation_keys", main._MUTATION_CONFIG_KEYS),
    ):
        initializer = re.search(rf"\b{cpp_name}\s*=\s*\{{([^}}]*)\}};", header)
        assert initializer is not None, f"Could not find {cpp_name} in SimulationConfig.hpp"
        cpp_keys = set(re.findall(r'"([^"]+)"', initializer.group(1)))
        assert python_keys == cpp_keys, f"Allowlist mismatch for {cpp_name}"


def test_results_endpoints_read_a_fixture_run(client, make_run):
    make_run(
        "run-a",
        stats_rows=[
            {"Tau": 0.5, "TotalLivingCells": 120, "MeanFitness": 1.02},
            {"Tau": 1.0, "TotalLivingCells": 150, "MeanFitness": 1.10},
        ],
        populations={1: ["", "(1,0)"]},
    )

    listing = client.get("/api/results")
    assert listing.status_code == 200
    assert [run["id"] for run in listing.json()] == ["run-a"]

    config = client.get("/api/results/run-a/config")
    assert config.status_code == 200
    assert config.json()["simulation_mode"] == "stochastic"

    summary = client.get("/api/results/run-a/summary")
    assert summary.status_code == 200
    assert summary.json()["final_population"] == 150

    stats = client.get("/api/results/run-a/stats")
    assert stats.status_code == 200
    assert "Tau" in stats.json()["columns"]


def test_muller_endpoint_returns_driver_signatures(client, make_run):
    make_run(
        "run-a",
        config={
            "simulation_mode": "stochastic",
            "mutations": [{"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.01}],
        },
        populations={1: ["", "(1,0)", "(2,0)"]},
    )

    response = client.get("/api/results/run-a/muller")

    assert response.status_code == 200
    data = response.json()
    assert data["driver_mutation_ids"] == [0]
    assert data["populations"]["Step"]


@pytest.mark.parametrize(
    "suffix",
    ["config", "summary", "stats", "muller", "population"],
)
def test_unknown_run_returns_404(client, suffix):
    assert client.get(f"/api/results/unknown/{suffix}").status_code == 404


def test_batch_start_rejects_unsupported_postprocess(client, valid_config):
    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "csv"},
    )

    assert response.status_code == 400


def test_batch_start_rejects_non_numeric_steps(client, valid_config):
    valid_config["steps"] = "many"

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400


@pytest.mark.parametrize("key", ["tau_steps", "log_level"])
def test_batch_start_rejects_unknown_top_level_key(client, valid_config, key):
    valid_config[key] = "unexpected"

    response = client.post("/api/simulation/batch/start", json={"configs": [valid_config]})

    assert response.status_code == 400
    assert f"unknown key '{key}'" in response.json()["detail"]


def test_batch_start_rejects_unknown_mutation_key(client, valid_config):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "probability": 0.01, "effect": 0.1, "effct": 0.2}
    ]

    response = client.post("/api/simulation/batch/start", json={"configs": [valid_config]})

    assert response.status_code == 400
    assert "mutations[0] has unknown key 'effct'" in response.json()["detail"]


@pytest.mark.parametrize("entry", [None, [], 1, "bad"])
def test_batch_start_rejects_non_object_mutation(client, valid_config, entry):
    valid_config["mutations"] = [entry]

    response = client.post("/api/simulation/batch/start", json={"configs": [valid_config]})

    assert response.status_code == 400
    assert response.json()["detail"].startswith("Run #1: mutations[0] must be an object")


def test_batch_start_rejects_unreachable_statistics_resolution(client, valid_config):
    valid_config["steps"] = 1000  # 1000 * 0.005 = 5 < 10

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "statistics_resolution" in response.json()["detail"]


def test_batch_start_rejects_gamma_limit_below_mean(client, valid_config):
    valid_config["mutations"] = [
        {
            "id": 0,
            "is_driver": True,
            "probability": 0.01,
            "effect_mode": "gamma",
            "effect_mean": 0.2,
            "effect_std": 0.1,
            "effect_direction": "positive",
            "effect_limit": 0.1,
        }
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "effect_limit" in response.json()["detail"]


def test_batch_start_rejects_neutral_tolerance_out_of_range(client, valid_config):
    valid_config["mutation_effect_neutral_tolerance"] = 1.0

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "mutation_effect_neutral_tolerance" in response.json()["detail"]


def test_batch_start_rejects_null_mutation_list(client, valid_config):
    valid_config["mutations"] = None

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "mutations" in response.json()["detail"]


def _post_batch_raw(client, payload):
    """Post a hand-crafted body: httpx refuses NaN/Infinity, client libraries do not."""
    return client.post(
        "/api/simulation/batch/start",
        content=json.dumps(payload),
        headers={"Content-Type": "application/json"},
    )


@pytest.mark.parametrize("bad_value", [float("nan"), float("inf")])
def test_batch_start_rejects_non_finite_gamma_fields(client, valid_config, bad_value):
    valid_config["mutations"] = [
        {
            "id": 0,
            "is_driver": True,
            "probability": 0.01,
            "effect_mode": "gamma",
            "effect_mean": bad_value,
            "effect_std": 0.02,
            "effect_direction": "positive",
            "effect_limit": 0.2,
        }
    ]

    response = _post_batch_raw(client, {"configs": [valid_config], "postprocess": "full"})

    assert response.status_code == 400
    assert "effect_mean" in response.json()["detail"]


@pytest.mark.parametrize("bad_value", [float("nan"), float("inf")])
def test_batch_start_rejects_non_finite_neutral_tolerance(client, valid_config, bad_value):
    valid_config["mutation_effect_neutral_tolerance"] = bad_value

    response = _post_batch_raw(client, {"configs": [valid_config], "postprocess": "full"})

    assert response.status_code == 400
    assert "mutation_effect_neutral_tolerance" in response.json()["detail"]


@pytest.mark.parametrize("effect_mode", ["constant", "gamma"])
def test_retained_mutation_effect_fields_pass_batch_validation(valid_config, effect_mode):
    valid_config["mutations"] = [
        {
            "id": 0,
            "is_driver": True,
            "probability": 0.01,
            "effect_mode": effect_mode,
            "effect": 0.1,
            "effect_mean": 0.05,
            "effect_std": 0.02,
            "effect_direction": "negative",
            "effect_limit": 0.2,
        }
    ]

    main._validate_web_batch_outputs([valid_config], "full")


def test_batch_start_rejects_overshoot_beyond_float_rounding(client, valid_config):
    # 1 + 5e-6 is a real sum above 1 (~42 float ulps), not rounding of an
    # exact-1 pool. Accepting it would let the first mutation claim the whole
    # nominal draw range.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 1.0},
        {"id": 1, "is_driver": False, "effect": 0.0, "probability": 5e-6},
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "total bernoulli" in response.json()["detail"]


def test_valid_hybrid_count_models_pass_batch_validation(valid_config):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.01},
        {"id": 1, "is_driver": False, "effect": 0.0, "count_model": "poisson", "lambda": 2.5},
    ]

    main._validate_web_batch_outputs([valid_config], "full")


def test_batch_start_rejects_poisson_without_lambda(client, valid_config):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "count_model": "poisson"}
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "lambda" in response.json()["detail"]


def test_batch_start_rejects_poisson_with_probability(client, valid_config):
    valid_config["mutations"] = [
        {
            "id": 0,
            "is_driver": True,
            "effect": 0.1,
            "count_model": "poisson",
            "lambda": 1.0,
            "probability": 0.01,
        }
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "probability" in response.json()["detail"]


def test_batch_start_rejects_bernoulli_with_lambda(client, valid_config):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.01, "lambda": 1.0}
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "lambda" in response.json()["detail"]


def test_batch_start_rejects_unknown_count_model(client, valid_config):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.01, "count_model": "binomial"}
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "count_model" in response.json()["detail"]


@pytest.mark.parametrize("bad_value", [float("nan"), float("inf"), -0.1, -1e-50, 1e39])
def test_batch_start_rejects_invalid_lambda(client, valid_config, bad_value):
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "count_model": "poisson", "lambda": bad_value}
    ]

    response = _post_batch_raw(client, {"configs": [valid_config], "postprocess": "full"})

    assert response.status_code == 400
    assert "lambda" in response.json()["detail"]


def test_batch_start_rejects_lambda_above_slot_cap(client, valid_config):
    # slot is a uint16, so a rate above 65536 could draw a count the snapshot
    # cannot store. Mirrors `kMaxPoissonLambda` in the C++ core.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "count_model": "poisson", "lambda": 65536.0 + 1.0}
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "lambda" in response.json()["detail"]


def test_batch_start_rejects_total_poisson_rate_above_slot_cap(client, valid_config):
    # A division draws one count at the summed rate, so Lambda is capped too.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "count_model": "poisson", "lambda": 40000.0},
        {"id": 1, "is_driver": False, "effect": 0.0, "count_model": "poisson", "lambda": 40000.0},
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "poisson" in response.json()["detail"]


def test_valid_poisson_at_slot_cap_passes_batch_validation(valid_config):
    # The boundary itself is inclusive, matching the C++ validator.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "count_model": "poisson", "lambda": 65536.0}
    ]

    main._validate_web_batch_outputs([valid_config], "full")


def test_batch_start_rejects_bernoulli_probability_sum_above_one(client, valid_config):
    # Two Bernoulli types share one uniform, so their probabilities must sum to
    # at most 1. The C++ config validator rejects this; the API must too.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.7},
        {"id": 1, "is_driver": False, "effect": 0.0, "probability": 0.7},
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "total bernoulli" in response.json()["detail"]


def test_batch_start_accepts_bernoulli_pool_rounded_to_float32(client, valid_config):
    # 0.2 and 0.8 become float32 values that sum to 1.0000000149 in the C++
    # core, which the shared tolerance accepts. The API must agree.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.2},
        {"id": 1, "is_driver": False, "effect": 0.0, "probability": 0.8},
    ]

    main._validate_web_batch_outputs([valid_config], "full")


@pytest.mark.parametrize("bad_model", [["bernoulli"], {"name": "bernoulli"}])
def test_batch_start_rejects_non_string_count_model(client, valid_config, bad_model):
    # An unhashable value must produce 400, not a TypeError surfacing as 500.
    valid_config["mutations"] = [
        {"id": 0, "is_driver": True, "effect": 0.1, "probability": 0.01, "count_model": bad_model}
    ]

    response = client.post(
        "/api/simulation/batch/start",
        json={"configs": [valid_config], "postprocess": "full"},
    )

    assert response.status_code == 400
    assert "count_model" in response.json()["detail"]


def test_start_conflicts_when_runner_is_busy(client, monkeypatch, valid_config):
    monkeypatch.setattr(main.runner, "is_running", lambda: True)

    response = client.post("/api/simulation/start", json={"config": valid_config})

    assert response.status_code == 409
