"""Rock scans become meshes that stand on the origin, face outwards and wear their own maps."""

import json

import numpy as np

from envgen import plants, rocks


def _scan(folder, name):
    """A box 20 x 10 x 30 cm, Y up and right-handed as glTF has it, off to one side of its origin."""
    corners = np.array([[x, y, z] for x in (1.0, 1.2) for y in (0.0, 0.1) for z in (0.0, 0.3)], "<f4")
    centre = corners.mean(axis=0)
    normals = ((corners - centre) / np.linalg.norm(corners - centre, axis=1, keepdims=True)).astype("<f4")
    faces = []
    for axis in range(3):
        for side in (0, 1):
            face = [i for i in range(8) if (i >> (2 - axis)) & 1 == side]
            for a, b, c in ((face[0], face[1], face[3]), (face[0], face[3], face[2])):
                outward = np.cross(corners[b] - corners[a], corners[c] - corners[a]) @ (corners[a] - centre) > 0
                faces.append([a, b, c] if outward else [a, c, b])
    index = np.array(faces, "<u2")
    uvs = np.zeros((8, 2), "<f4")
    parts = [corners.tobytes(), normals.tobytes(), uvs.tobytes(), index.tobytes()]
    offsets = np.cumsum([0, *map(len, parts)])
    accessor = [(5126, 8, "VEC3"), (5126, 8, "VEC3"), (5126, 8, "VEC2"), (5123, index.size, "SCALAR")]
    scene = {
        "accessors": [{"bufferView": i, "componentType": kind, "count": count, "type": shape} for i, (kind, count, shape) in enumerate(accessor)],
        "bufferViews": [{"buffer": 0, "byteOffset": int(offsets[i]), "byteLength": len(part)} for i, part in enumerate(parts)],
        "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2}, "indices": 3}]}],
    }
    (folder / f"{name}_scene.gltf").write_text(json.dumps(scene))
    (folder / f"{name}_scene.bin").write_bytes(b"".join(parts))


def _outward(mesh):
    a, b, c = (mesh.positions[mesh.triangles[:, corner]] for corner in range(3))
    return (np.einsum("ij,ij->i", np.cross(b - a, c - a), mesh.normals[mesh.triangles[:, 0]]) > 0).all()


def test_a_scan_is_turned_to_the_engines_axes(tmp_path):
    _scan(tmp_path, "box")
    (piece,) = rocks.read_gltf(tmp_path / "box_scene.gltf", tmp_path / "box_scene.bin")
    assert np.allclose(np.ptp(piece[0], axis=0), [20, 30, 10], atol=1e-3)
    assert np.allclose(piece[0].min(axis=0), [-10, -15, 0], atol=1e-3)


def test_every_rock_is_written_once_and_faces_out(tmp_path):
    folder = tmp_path / "rocks"
    folder.mkdir()
    names = sorted({*rocks.GROUPS, *rocks.BOULDERS})
    for name in names:
        _scan(folder, name)
    (tmp_path / "materials.json").write_text(json.dumps({"rocks": {name: {} for name in names}}))
    index = rocks.convert(tmp_path)
    record = json.loads(index.read_text())
    assert len(record) == 1 + len(rocks.GROUPS) + len(rocks.BOULDERS)
    for name, rock in record.items():
        if name == "key":
            continue
        mesh = plants.read(folder / rock["file"])
        assert _outward(mesh), name
        assert rock["set"] in names
    boulder = plants.read(folder / record["boulder_0"]["file"])
    assert np.isclose(np.ptp(boulder.positions[:, :2], axis=0).max(), rocks.BOULDER_WIDE_CM, atol=0.1)
    written = (folder / record["stones_0"]["file"]).stat().st_mtime_ns
    rocks.convert(tmp_path)
    assert (folder / record["stones_0"]["file"]).stat().st_mtime_ns == written
