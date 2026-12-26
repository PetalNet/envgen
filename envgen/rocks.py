"""Scanned rocks, made ready for the level: single boulders, and small groups of loose stones.

`fetch-materials.ps1` downloads the scans that `materials.json` pins. This turns them into the mesh format plants use
(plants.py), standing on the origin with Z up, in centimetres, and writes `rocks.json` to say which mesh wears which scan.
"""

from __future__ import annotations

import hashlib
import json
from pathlib import Path

import numpy as np

from . import plants

VERSION = 1
# Each group is strewn from one scan's stones, so that one set of maps covers it.
GROUPS = ("namaqualand_stones_01", "namaqualand_stones_01", "namaqualand_rocks_01", "namaqualand_stones_01", "namaqualand_rocks_01",
          "namaqualand_stones_01")
BOULDERS = ("namaqualand_boulder_03", "namaqualand_boulder_05", "namaqualand_boulder_06")
STONES_IN_A_GROUP = 14
GROUP_RADIUS_CM = 170.0
BOULDER_WIDE_CM = 170.0  # a boulder's longest side at scale 1

Piece = tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]  # positions, normals, uvs, triangles


def read_gltf(document: Path, binary: Path) -> list[Piece]:
    """Each object of a scan, in centimetres with Z up, on its own origin: middle of its footprint, at its lowest point."""
    scene = json.loads(document.read_text(encoding="utf-8"))
    data = binary.read_bytes()
    kinds = {5123: "<u2", 5125: "<u4", 5126: "<f4"}
    widths = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}

    def values(number: int) -> np.ndarray:
        accessor = scene["accessors"][number]
        view = scene["bufferViews"][accessor["bufferView"]]
        width, kind = widths[accessor["type"]], np.dtype(kinds[accessor["componentType"]])
        if view.get("byteStride", width * kind.itemsize) != width * kind.itemsize:
            raise ValueError(f"{document.name}: interleaved vertices are not read")
        start = view.get("byteOffset", 0) + accessor.get("byteOffset", 0)
        return np.frombuffer(data, kind, accessor["count"] * width, start).reshape(-1, width)

    pieces = []
    for mesh in scene["meshes"]:
        for part in mesh["primitives"]:
            # The file is right-handed with Y up and the engine left-handed with Z up: trading Y for Z is the change of both.
            positions = values(part["attributes"]["POSITION"])[:, [0, 2, 1]].astype(float) * 100
            normals = values(part["attributes"]["NORMAL"])[:, [0, 2, 1]].astype(float)
            middle = (positions.min(axis=0) + positions.max(axis=0)) / 2
            positions = positions - [middle[0], middle[1], positions[:, 2].min()]
            triangles = values(part["indices"]).reshape(-1, 3).astype(np.int64)[:, ::-1]
            pieces.append((positions, normals, values(part["attributes"]["TEXCOORD_0"]).astype(float), triangles))
    return pieces


def _mesh(pieces: list[Piece]) -> plants.Mesh:
    first, triangles = 0, []
    for piece in pieces:
        triangles.append(piece[3] + first)
        first += len(piece[0])
    colours = np.tile([1.0, 1.0, 1.0, 0.0], (first, 1))
    return plants.Mesh(*(np.concatenate([piece[part] for piece in pieces]) for part in range(3)), colours, np.concatenate(triangles))


def _turn(rng: np.random.Generator, tip: float) -> np.ndarray:
    """A turn about the vertical after a tip of about `tip` radians any way."""
    yaw, x, y = rng.uniform(0, 2 * np.pi), rng.normal(0, tip), rng.normal(0, tip)
    about_z = np.array([[np.cos(yaw), -np.sin(yaw), 0], [np.sin(yaw), np.cos(yaw), 0], [0, 0, 1]])
    about_x = np.array([[1, 0, 0], [0, np.cos(x), -np.sin(x)], [0, np.sin(x), np.cos(x)]])
    about_y = np.array([[np.cos(y), 0, np.sin(y)], [0, 1, 0], [-np.sin(y), 0, np.cos(y)]])
    return about_z @ about_x @ about_y


def group(pieces: list[Piece], rng: np.random.Generator) -> plants.Mesh:
    """Loose stones as they lie: a few large, more small, each settled into the ground by a different depth."""
    strewn = []
    for _ in range(STONES_IN_A_GROUP):
        positions, normals, uvs, triangles = pieces[rng.integers(len(pieces))]
        turn = _turn(rng, 0.35)
        size = np.clip(rng.lognormal(-0.25, 0.55), 0.3, 2.4)
        placed = positions @ turn.T * size
        away, angle = GROUP_RADIUS_CM * rng.uniform(0, 1) ** 0.65, rng.uniform(0, 2 * np.pi)
        tall = np.ptp(placed[:, 2])
        at = [away * np.cos(angle), away * np.sin(angle), -placed[:, 2].min() - tall * rng.uniform(0.12, 0.5)]
        strewn.append((placed + at, normals @ turn.T, uvs, triangles))
    return _mesh(strewn)


def boulder(pieces: list[Piece]) -> plants.Mesh:
    positions, normals, uvs, triangles = pieces[0]
    size = BOULDER_WIDE_CM / np.ptp(positions[:, :2], axis=0).max()
    return _mesh([(positions * size, normals, uvs, triangles)])


def convert(materials: Path) -> Path:
    """Write every rock mesh into `materials`/rocks beside its maps, unless they are there already. Returns the index."""
    folder = materials / "rocks"
    index = folder / "rocks.json"
    pinned = json.loads((materials / "materials.json").read_text(encoding="utf-8"))["rocks"]
    key = hashlib.sha256(json.dumps([VERSION, pinned]).encode() + Path(__file__).read_bytes()).hexdigest()[:16]
    if index.is_file():
        held = json.loads(index.read_text(encoding="utf-8"))
        if held.get("key") == key and all((folder / rock["file"]).is_file() for name, rock in held.items() if name != "key"):
            return index
    scans = {name: read_gltf(folder / f"{name}_scene.gltf", folder / f"{name}_scene.bin") for name in pinned}
    record: dict = {"key": key}
    for number, scan in enumerate(GROUPS):
        group(scans[scan], np.random.default_rng([7, number])).write(folder / f"stones_{number}.egm")
        record[f"stones_{number}"] = {"file": f"stones_{number}.egm", "set": scan}
    for number, scan in enumerate(BOULDERS):
        boulder(scans[scan]).write(folder / f"boulder_{number}.egm")
        record[f"boulder_{number}"] = {"file": f"boulder_{number}.egm", "set": scan}
    index.write_text(json.dumps(record, indent=1), encoding="utf-8")
    return index
