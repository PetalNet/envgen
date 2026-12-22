"""A map of many tiles: the tiles share one grid, and each gets a far stand-in."""

import json

import numpy as np
import pytest
from PIL import Image

from envgen import frame, world
from envgen.resolve import ResolveError


def test_tiles_share_edges_and_surround_the_point():
    plan = world.layout(39.5, -98.35, 3000)
    assert plan["count"] == 3 and plan["size_m"] == 3 * world.TILE_M
    easts = sorted({tile["east_m"] for tile in plan["tiles"]})
    norths = sorted({tile["north_m"] for tile in plan["tiles"]})
    assert np.allclose(np.diff(easts), world.TILE_M) and np.allclose(np.diff(norths), world.TILE_M)
    assert np.mean(easts) == plan["east_m"] and np.mean(norths) == plan["north_m"]
    assert len({tile["id"] for tile in plan["tiles"]}) == 9


def test_even_counts_put_the_point_where_four_tiles_meet():
    plan = world.layout(39.5, -98.35, 2016)
    assert plan["count"] == 2
    assert {abs(tile["east_m"] - plan["east_m"]) for tile in plan["tiles"]} == {world.TILE_M / 2}


def test_the_middle_is_built_first():
    plan = world.layout(39.5, -98.35, 5000)
    order = world.nearest_first(plan)
    assert order[0]["east_m"] == plan["east_m"] and order[0]["north_m"] == plan["north_m"]
    assert {order[-1]["row"], order[-1]["column"]} <= {0, plan["count"] - 1}


def test_a_map_has_a_largest_size_and_a_place():
    with pytest.raises(ResolveError):
        world.layout(39.5, -98.35, 30000)
    with pytest.raises(ResolveError):
        world.layout(60.0, -98.35, 3000)


def _tile(directory, height_m, seed=3):
    directory.mkdir()
    size = 2017
    heights, mid, z_scale = frame.encode_heights(np.full((size, size), height_m) + np.linspace(0, 4, size)[None, :])
    Image.fromarray(frame.to_unreal_layout(heights)).save(directory / "heightmap.png")
    Image.new("RGB", (64, 64), (90, 110, 70)).save(directory / "macro_colour.png")
    (directory / "build.json").write_text(json.dumps({
        "seed": seed, "target_date": "2026-06",
        "georeference": {"crs": "EPSG:32614", "origin_height_m": height_m + 2, "true_north_from_grid_north_deg": 0.4,
                         "vertical_datum": "NAVD88"},
        "landscape": {"heightmap": "heightmap.png", "vertices": size, "scale": [50.0, 50.0, z_scale],
                      "location_cm": [-50400.0, -50400.0, (mid - (height_m + 2)) * 100]},
        "macro_colour": {"file": "macro_colour.png"},
        "lighting": {"date": "2026-06-15", "solar_time": "10:30", "grid_azimuth_deg": 120, "elevation_deg": 50,
                     "sun_lux": 90000, "exposure_ev100": 14},
        "stencil_classes": {"ground": 1},
        "sources": {"elevation": {"license": "public domain"}},
        "internal_only": False,
    }))
    return directory


def test_far_stand_in_keeps_the_ground_where_it_is(tmp_path):
    build = _tile(tmp_path / "a", 300.0)
    proxy = world.write_proxy(build)
    heights = np.asarray(Image.open(build / proxy["height"]), dtype=np.float64)
    assert heights.shape == (world.PROXY_VERTICES, world.PROXY_VERTICES)
    up = proxy["low_m"] + heights / 65535 * (proxy["high_m"] - proxy["low_m"])
    # The ramp rises four metres from west to east, about the tile's own origin two metres up it.
    assert up[:, 0] == pytest.approx(-2.0, abs=0.02) and up[:, -1] == pytest.approx(2.0, abs=0.02)
    assert Image.open(build / proxy["colour"]).size == (world.PROXY_PIXELS, world.PROXY_PIXELS)


def test_world_places_each_tile_from_one_origin(tmp_path):
    plan = world.layout(39.5, -98.35, 2016)
    order = world.nearest_first(plan)
    built = [order[0] | {"build": str(_tile(tmp_path / "a", 300.0))}, order[1] | {"build": str(_tile(tmp_path / "b", 310.0))}]
    made = world.write_world(plan, built, "plains", tmp_path / "world.json", surround=False)
    assert made == json.loads((tmp_path / "world.json").read_text())
    first, second = made["tiles"]
    assert first["offset_cm"][2] == 0 and second["offset_cm"][2] == pytest.approx(1000.0)
    assert abs(first["offset_cm"][0]) == abs(first["offset_cm"][1]) == world.TILE_M * 50
    assert made["georeference"]["origin_easting_m"] == plan["east_m"]
    assert made["tiles_planned"] == 4 and first["level"] == f"/Game/EnvGen/Tiles/{first['id']}/Tile"
