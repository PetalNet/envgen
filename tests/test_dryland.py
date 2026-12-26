"""Dry land: the plants themselves, what grows where, and that nothing stands on a road or in a wash."""

import json

import numpy as np
import pytest

from envgen import dryland, plants
from envgen.site import Tile


@pytest.mark.parametrize("kind", list(plants.VARIANTS))
def test_a_plant_is_sound_and_stands_on_its_root(kind):
    mesh = plants.build(kind, 0, 3)
    assert np.isfinite(mesh.positions).all() and np.isfinite(mesh.normals).all()
    assert np.allclose(np.linalg.norm(mesh.normals, axis=1), 1, atol=1e-3)
    assert mesh.triangles.min() >= 0 and mesh.triangles.max() < len(mesh.positions)
    assert -30 < mesh.positions[:, 2].min() < 1  # rooted in the ground, not over it
    assert (mesh.colours >= 0).all() and mesh.colours[:, :3].max() < 0.95
    assert len(mesh.triangles) < 700_000
    # The engine lights a leaf by which way its corners run: where that disagrees with its normals, it is lit inside out.
    a, b, c = (mesh.positions[mesh.triangles[:, corner]] for corner in range(3))
    face = np.cross(b - a, c - a)
    along = np.einsum("ij,ij->i", face, mesh.normals[mesh.triangles].sum(axis=1))
    size = np.linalg.norm(face, axis=1)
    assert size[along < 0].sum() < 0.03 * size.sum()


def test_a_plant_is_the_same_for_a_seed_and_another_for_another():
    first, again, other = plants.build("bursage", 0, 3), plants.build("bursage", 0, 3), plants.build("bursage", 0, 4)
    assert np.array_equal(first.positions, again.positions)
    assert len(first.positions) != len(other.positions) or not np.allclose(first.positions, other.positions)


def test_the_outside_of_a_limb_faces_out():
    build = plants.Builder(np.random.default_rng(1))
    build.tube(np.array([[0, 0, 0], [0, 0, 5], [0, 0, 10.0]]), np.ones(3), 8, np.array([0.1, 0.1, 0.1]))
    mesh = build.mesh()
    a, b, c = (mesh.positions[mesh.triangles[:, corner]] for corner in range(3))
    outward = (a + b + c) / 3 * [1, 1, 0]
    assert (np.einsum("ij,ij->i", np.cross(b - a, c - a), outward) > 0).all()


def test_a_mesh_file_reads_back(tmp_path):
    mesh = plants.build("bunch_grass", 0, 1)
    mesh.write(tmp_path / "tuft.egm")
    back = plants.read(tmp_path / "tuft.egm")
    assert np.allclose(back.positions, mesh.positions, atol=1e-3)
    assert np.array_equal(back.triangles, mesh.triangles)


def test_every_community_names_plants_there_are():
    codes = [code for community in dryland.COMMUNITIES.values() for code in community["codes"]]
    assert len(codes) == len(set(codes))
    for community in dryland.COMMUNITIES.values():
        assert set(community["plants"]) | set(community["trees"]) | {community["bank_tree"]} <= set(plants.VARIANTS)
        assert sum(community["trees"].values()) == pytest.approx(1)


def test_green_country_is_not_dry():
    index, share = dryland.community_grid(np.full((20, 20), 7304))
    assert share == 0 and (index == -1).all()


def test_a_road_through_dry_land_does_not_end_it():
    codes = np.full((20, 20), 7109)
    codes[9:11] = 7299
    index, _ = dryland.community_grid(codes)
    assert (index == dryland.NAMES.index("cactus scrub")).all()


def test_water_gathers_down_a_valley():
    across = np.abs(np.arange(41) - 20)[None] * 0.5
    height = across + np.arange(60)[::-1, None] * 0.2
    area = dryland.drainage(height, 4.0)
    assert area[-3].argmax() == 20
    assert area[-3, 20] > area[10, 20] > area[10, 5]
    # All the land drains off the edge, none of it lost.
    edge = np.concatenate([area[0], area[-1], area[1:-1, 0], area[1:-1, -1]])
    assert edge.sum() == pytest.approx(height.size * 16)


@pytest.fixture(scope="module")
def land():
    quad, vertices = 0.5, 505  # 252 m
    steps = np.arange(vertices) * quad - 126
    east, north = np.meshgrid(steps, -steps)
    height = np.abs(east) * 0.06 + north * 0.03 + 12
    codes = np.full((26, 26), 7109)
    clear = np.zeros((252, 252), bool)
    clear[:, 180:190] = True  # a road, 54 to 64 m east
    ground, share, surface, slopes = dryland.survey(codes, np.full((26, 26), 224), 10.0, height, quad, None, 0.0, clear)
    return ground, share, surface, slopes


def test_plants_keep_off_roads_and_out_of_the_bed(land):
    ground, share, surface, _ = land
    assert share == 1
    standing = dryland.scatter(ground, 252.0, [], 5)
    assert {"saguaro", "bursage", "creosote", "cholla", "palo_verde"} <= set(standing)
    everything = np.concatenate(list(standing.values()))
    assert len(everything) > 500
    on_road = (everything[:, 0] > 54.5) & (everything[:, 0] < 63.5)
    assert on_road.sum() == 0
    bed = ground.at(ground.bed, everything[:, 0], everything[:, 1])
    assert ground.bed.max() > 0.7  # there is a wash
    assert (bed > 0.5).mean() < 0.02


def test_an_instance_stands_on_the_ground(land):
    ground, _, surface, _ = land
    rows = np.array([[10.0, 20.0, 5.0, 0.0], [-40.0, 3.0, 7.0, 0.0]])
    tables = np.concatenate(dryland.instances("saguaro", rows, 5, surface))
    for x, y, z, *_ in tables:
        assert z / 100 == pytest.approx(abs(y / 100) * 0.06 + x / 100 * 0.03 + 12, abs=0.05)


def test_a_stone_lies_with_its_slope(land):
    ground, _, surface, slopes = land
    table = np.concatenate([rows for name, rows in dryland.stones(ground, 252.0, 5, surface, slopes).items() if name.startswith("stones")])
    east_side = table[table[:, 1] > 1000]
    # Up to the north at 3 %, up to the east at 6 %: the engine pitches the nose up, and rolls the right side down.
    assert np.allclose(np.median(east_side[:, 4]), np.degrees(np.arctan(0.03)), atol=0.1)
    assert np.allclose(np.median(east_side[:, 5]), -np.degrees(np.arctan(0.06)), atol=0.1)


def test_crowns_become_the_trees_of_the_place(land, tmp_path):
    ground, _, surface, slopes = land
    record = {"kind": "broadleaf"}
    records = [record | {"east_m": 5.0 + 9 * i, "north_m": -30.0, "height_m": height, "crown_radius_m": radius}
               for i, (height, radius) in enumerate([(7.5, 1.2), (4.0, 2.6), (3.5, 2.2)])]
    made = dryland.write(tmp_path, ground, 252.0, records, surface, slopes, 5)
    assert made["crowns"] == 3 and made["trees_elsewhere"] == []
    table = np.fromfile(tmp_path / "dryland.bin", "<f4").reshape(-1, len(dryland.COLUMNS))
    assert len(table) == made["count"] == sum(mesh["count"] for mesh in made["meshes"])
    tallest = [mesh for mesh in made["meshes"] if mesh["kind"] == "saguaro"]
    at = np.concatenate([table[mesh["first"]:mesh["first"] + mesh["count"]] for mesh in tallest])
    assert (np.hypot(at[:, 0] + 3000, at[:, 1] - 500) < 1).any()
    for mesh in made["meshes"]:
        if "file" in mesh:
            assert (tmp_path / mesh["file"]).is_file()
    json.dumps({key: value for key, value in made.items()})


def test_vegetation_is_left_out_where_nothing_is_dry(tmp_path):
    from rasterio.io import MemoryFile

    from envgen import resolve

    def service(value):
        def get(url, **_):
            with MemoryFile() as held:
                with held.open(driver="GTiff", width=40, height=40, count=1, dtype="int16") as out:
                    out.write(np.full((1, 40, 40), value, np.int16))
                return held.read()
        return get

    centre = (500000.0, 3600000.0)
    assert resolve.fetch_vegetation("EPSG:32612", centre, 200.0, tmp_path / "v.tif", service(7304)) is None
    found = resolve.fetch_vegetation("EPSG:32612", centre, 200.0, tmp_path / "v.tif", service(7109))
    assert found["path"] == "v.tif" and (tmp_path / "v.tif").is_file()
    assert Tile(0, 0, 0.5, 2016).size_m == 1008


def test_nobody_is_set_down_in_a_cactus(tmp_path):
    from envgen import views

    # One saguaro 10 m east and 20 m north, drawn at one and a half times its size.
    np.array([[2000, 1000, 0, 0, 0, 0, 1.5, 1.5]], "<f4").tofile(tmp_path / "dryland.bin")
    manifest = {"dryland": {"file": "dryland.bin", "count": 1, "columns": list(dryland.COLUMNS), "meshes": [
        {"name": "saguaro_0", "first": 0, "count": 1, "height_cm": 500, "radius_cm": 100}]}}
    grid = np.array([[10.0, 20.0], [12.0, 20.0], [13.0, 20.0], [20.0, 10.0]])
    assert views._off_the_plants(grid, manifest, tmp_path).tolist() == [[13.0, 20.0], [20.0, 10.0]]
    assert views._off_the_plants(grid, {}, tmp_path) is grid
