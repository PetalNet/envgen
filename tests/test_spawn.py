"""Where a vehicle is set down: open, level ground near the middle, in the map's own frame."""
import json
from pathlib import Path
from types import SimpleNamespace

import numpy as np
from PIL import Image

from envgen import package, views


def write_tile(build: Path, trees=(), slope_m: float = 0.0) -> dict:
    """A 200 m tile of 1 m quads whose ground rises `slope_m` over its width, eastwards."""
    build.mkdir(parents=True)
    rise = np.linspace(0, slope_m, 201)[:, None] * np.ones((1, 201))  # rows run east, columns north
    Image.fromarray((32768 + rise * 100 / 100 * 128).astype(np.uint16)).save(build / "heightmap.png")
    (build / "trees.json").write_text(json.dumps({"trees": [list(tree) for tree in trees]}))
    manifest = {
        "tile": {"size_m": 200.0},
        "landscape": {"heightmap": "heightmap.png", "scale": [100.0, 100.0, 100.0], "location_cm": [-10000.0, -10000.0, 0.0]},
        "trees": {"file": "trees.json"},
    }
    (build / "build.json").write_text(json.dumps(manifest))
    return manifest


def test_open_level_ground_gives_the_middle(tmp_path):
    spot = views.spawn_point(write_tile(tmp_path / "build"), tmp_path / "build")
    assert spot == {"north_m": 0.0, "east_m": 0.0, "up_m": 0.0}


def test_a_tree_in_the_middle_moves_the_spot_clear_of_its_crown(tmp_path):
    manifest = write_tile(tmp_path / "build", trees=[(0.0, 0.0, 12.0, 4.0)])
    spot = views.spawn_point(manifest, tmp_path / "build")
    assert np.hypot(spot["east_m"], spot["north_m"]) >= 15.0


def test_a_hillside_still_gives_a_spot_and_its_height_is_the_grounds(tmp_path):
    manifest = write_tile(tmp_path / "build", slope_m=40.0)  # one in five: nowhere is level
    spot = views.spawn_point(manifest, tmp_path / "build")
    assert spot is not None
    assert abs(spot["up_m"] - (spot["east_m"] + 100.0) * 0.2) < 0.2


def test_a_build_without_a_heightmap_has_no_spot(tmp_path):
    assert views.spawn_point({"tile": {"size_m": 200.0}, "landscape": {}}, tmp_path) is None


def test_a_map_of_many_tiles_takes_the_spot_from_the_middle_tile_and_moves_it_into_the_maps_frame(tmp_path):
    write_tile(tmp_path / "tiles" / "r00c00" / "build")
    write_tile(tmp_path / "tiles" / "r00c01" / "build")
    world = {"tiles": [{"id": "r00c00", "offset_cm": [-10000.0, -10000.0, 0.0]},
                       {"id": "r00c01", "offset_cm": [2000.0, 3000.0, -150.0]}]}
    job = SimpleNamespace(work=tmp_path, build_json=tmp_path / "build" / "build.json")
    assert package._spawn(job, world) == {"north_m": 20.0, "east_m": 30.0, "up_m": -1.5}


def test_a_middle_tile_that_was_not_built_falls_back_to_the_next_nearest(tmp_path):
    write_tile(tmp_path / "tiles" / "far" / "build")
    world = {"tiles": [{"id": "gone", "offset_cm": [0.0, 0.0, 0.0]}, {"id": "far", "offset_cm": [20000.0, 0.0, 0.0]}]}
    job = SimpleNamespace(work=tmp_path, build_json=tmp_path / "build" / "build.json")
    assert package._spawn(job, world)["north_m"] == 200.0
