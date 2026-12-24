import json

import pytest

from envgen import flight

ENVIRONMENT = {
    "name": "meadow", "engine": "UE_5.8", "map": "/Game/EnvGen/Maps/Site", "tile": {"size_m": 1008.0},
    "georeference": {"origin_latitude_deg": 40.5, "origin_longitude_deg": -100.25, "origin_height_m": 512.0,
                     "true_north_from_grid_north_deg": -1.5},
    "spawn": {"north_m": 15.0, "east_m": -5.0, "up_m": 0.75},
}


def test_the_flight_record_starts_the_map_at_its_origin_with_the_vehicle_above_its_spawn_spot():
    record = flight.describe(ENVIRONMENT, "Windows/Game.exe", "abc123")
    assert record["args"] == ["/Game/EnvGen/Maps/Site?game=/Script/ProjectAirSim.ProjectAirSimGameMode", "-EnvGenControl=8998"]
    assert record["conditions_port"] == 8998
    assert record["home"] == {"latitude": 40.5, "longitude": -100.25, "altitude": 512.0}
    # North-east-down: above the ground is negative, by the ground's height there and the clearance.
    assert record["spawn"] == {"north_m": 15.0, "east_m": -5.0, "down_m": -2.75}
    assert (record["engine"], record["projectairsim_ref"], record["flight_version"]) == ("5.8", "abc123", 1)
    assert "1.008 km" in record["title"]


def test_an_environment_without_a_spawn_spot_sets_the_vehicle_down_at_the_origin():
    record = flight.describe({key: value for key, value in ENVIRONMENT.items() if key != "spawn"}, "x.exe", "abc")
    assert record["spawn"] == {"north_m": 0.0, "east_m": 0.0, "down_m": -2.0}


def test_staging_refuses_a_checkout_whose_libraries_are_not_built(tmp_path):
    (tmp_path / "pas" / "unreal" / "Blocks" / "Plugins" / "ProjectAirSim").mkdir(parents=True)
    with pytest.raises(FileNotFoundError, match="simlibs_release"):
        flight.stage(tmp_path / "entry", tmp_path / "pas", tmp_path / "project")


def test_staging_lays_out_a_project_with_the_level_and_both_plugins(tmp_path):
    plugins = tmp_path / "pas" / "unreal" / "Blocks" / "Plugins"
    for name in ("ProjectAirSim/SimLibs", "Drone"):
        (plugins / name).mkdir(parents=True)
    (tmp_path / "entry" / "Content" / "EnvGen").mkdir(parents=True)
    (tmp_path / "entry" / "Plugins" / "EnvGen").mkdir(parents=True)
    flight.stage(tmp_path / "entry", tmp_path / "pas", tmp_path / "project")
    names = [plugin["Name"] for plugin in json.loads((tmp_path / "project" / "EnvGenHost.uproject").read_text())["Plugins"]]
    assert {"EnvGen", "ProjectAirSim", "Drone"} <= set(names) and "PythonScriptPlugin" not in names and "Rover" not in names
    assert '+DirectoriesToAlwaysCook=(Path="/Drone")' in (tmp_path / "project" / "Config" / "DefaultGame.ini").read_text()
    assert (tmp_path / "project" / "Plugins" / "ProjectAirSim" / "SimLibs").is_dir()
