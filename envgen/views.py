"""Where to look at a built environment from: the same kinds of view for every map.

An environment has to hold up from far above, in low flight, at eye level and close to the ground. The plan puts
cameras at each of those levels, at places chosen from what the build found (trees, buildings, open ground), so
two builds of one place are compared view for view and a new place gets the same scrutiny without hand-set poses.

Positions are metres east and north of the tile centre and metres above the ground under the camera. A heading is
degrees clockwise from grid north; a pitch is degrees above the horizon.
"""

from __future__ import annotations

import json
import math
from pathlib import Path

import numpy as np

LEVELS = ("high", "low", "eye", "close", "world", "conditions")
# What the live conditions are checked against: one view through a day, the weather and the year.
CONDITIONS = (
    ("dawn", "time=6.2 day=172 cloud=0.2 fog=0.15 rain=0 snow=0 snowfall=0"),
    ("noon-summer", "time=12 day=172 cloud=0.25 fog=0 rain=0 snow=0 snowfall=0"),
    ("dusk", "time=19.4 day=172 cloud=0.4 fog=0 rain=0 snow=0 snowfall=0"),
    ("night", "time=23 day=172 cloud=0.1 fog=0 rain=0 snow=0 snowfall=0"),
    ("overcast", "time=13 day=172 cloud=1 fog=0.1 rain=0 snow=0 snowfall=0"),
    ("rain", "time=14 day=120 cloud=1 fog=0.2 rain=0.8 snow=0 snowfall=0"),
    ("fog", "time=9 day=290 cloud=0.6 fog=0.8 rain=0 snow=0 snowfall=0"),
    ("autumn", "time=14 day=295 cloud=0.2 fog=0 rain=0 snow=0 snowfall=0"),
    ("bare-winter", "time=13 day=40 cloud=0.2 fog=0 rain=0 snow=0 snowfall=0"),
    ("noon-winter", "time=12 day=15 cloud=0.3 fog=0 rain=0 snow=0.6 snowfall=0"),
    ("snowing", "time=11 day=20 cloud=1 fog=0.25 rain=0 snow=0.5 snowfall=0.8"),
)
# The cloud layer starts at 1.8 km (0.7 km in rain); a camera above it sees cloud, not the map.
OVERVIEW_CEILING_M = 1500.0
EYE_M = 1.7
CLOSE_M = 0.35


def _view(name: str, level: str, east: float, north: float, agl: float, heading: float, pitch: float, fov: float = 75) -> dict:
    return {"name": name, "level": level, "east_m": round(east, 2), "north_m": round(north, 2), "agl_m": agl,
            "heading_deg": round(heading % 360, 1), "pitch_deg": pitch, "fov_deg": fov}


def _looking_at(name: str, level: str, target: tuple[float, float], distance: float, bearing: float, agl: float, pitch: float) -> dict:
    """Stand `distance` from the target on the given bearing from it, and face it."""
    east = target[0] + distance * math.sin(math.radians(bearing))
    north = target[1] + distance * math.cos(math.radians(bearing))
    return _view(name, level, east, north, agl, bearing + 180, pitch)


def _spread(points: np.ndarray, count: int, rng: np.random.Generator) -> np.ndarray:
    """A few points far from each other: the first at random, each next the one furthest from those chosen."""
    if len(points) <= count:
        return points
    chosen = [int(rng.integers(len(points)))]
    distance = np.linalg.norm(points - points[chosen[0]], axis=1)
    while len(chosen) < count:
        chosen.append(int(distance.argmax()))
        distance = np.minimum(distance, np.linalg.norm(points - points[chosen[-1]], axis=1))
    return points[chosen]


def _open_ground(reach: float, step: float, trees: np.ndarray, footprints: np.ndarray, clear_m: float = 15.0) -> np.ndarray:
    """Open ground: places on a grid with no tree within `clear_m` and clear of every building's footprint."""
    grid = np.array([(east, north) for east in np.arange(-reach, reach, step) for north in np.arange(-reach, reach, step)])
    if len(trees) and len(grid):
        from scipy.spatial import cKDTree

        distance, _ = cKDTree(trees[:, :2]).query(grid)
        grid = grid[distance > clear_m]
    if len(footprints) and len(grid):
        # A camera standing in a building photographs nothing: keep clear of every footprint.
        for start in range(0, len(footprints), 500):
            part = footprints[start:start + 500]
            apart = np.hypot(grid[:, None, 0] - part[None, :, 0], grid[:, None, 1] - part[None, :, 1])
            grid = grid[(apart > part[None, :, 3] + 3).all(axis=1)]
    return grid


def _off_the_plants(grid: np.ndarray, manifest: dict, build: Path, clear_m: float = 1.0) -> np.ndarray:
    """The places of a grid that stand in no desert plant or boulder: they are no trees of the inventory, and as solid."""
    dryland = manifest.get("dryland", {})
    if not len(grid) or not dryland.get("count") or not (build / dryland["file"]).is_file():
        return grid
    from scipy.spatial import cKDTree

    table = np.fromfile(build / dryland["file"], "<f4").reshape(-1, len(dryland["columns"]))
    kept = np.ones(len(grid), bool)
    for mesh in dryland["meshes"]:
        boulder = mesh["name"].startswith("boulder")
        if not boulder and mesh.get("height_cm", 0) < 60:
            continue
        rows = table[mesh["first"]:mesh["first"] + mesh["count"]]
        # The table is in the engine's axes: north, then east.
        near = cKDTree(rows[:, [1, 0]] / 100).query_ball_point(grid, 12.0)
        reach = rows[:, 6] * mesh.get("radius_cm", 100) / 100 + clear_m
        for index in np.flatnonzero(kept):
            around = np.asarray(near[index], int)
            apart = np.hypot(rows[around, 1] / 100 - grid[index, 0], rows[around, 0] / 100 - grid[index, 1])
            kept[index] = (apart > reach[around]).all()
    return grid[kept] if kept.any() else grid


SPAWN_REACH_M = 150.0
SPAWN_LEVEL_M = 0.25


def spawn_point(manifest: dict, build: Path) -> dict | None:
    """Where a vehicle can be set down: the open, level spot nearest the middle of the map. Metres north and east
    of the origin, and the ground's height above it there. None when the build has no usable heightmap or nothing
    within reach of the middle is clear of trees and buildings."""
    from PIL import Image

    landscape = manifest.get("landscape", {})
    if not landscape.get("heightmap") or not (build / landscape["heightmap"]).is_file():
        return None
    heights = np.asarray(Image.open(build / landscape["heightmap"])).astype(np.float64)
    # Unreal's landscape encoding: 128 steps to a unit of scale, centred on 32768. Columns run north, rows east.
    up = ((heights - 32768.0) / 128.0 * landscape["scale"][2] + landscape["location_cm"][2]) / 100.0
    quad = landscape["scale"][0] / 100.0
    west, south = landscape["location_cm"][1] / 100.0, landscape["location_cm"][0] / 100.0
    trees = np.empty((0, 4))
    if manifest.get("trees", {}).get("file") and (build / manifest["trees"]["file"]).is_file():
        table = json.loads((build / manifest["trees"]["file"]).read_text())
        trees = np.array([row[:4] for row in table["trees"]], dtype=float).reshape(-1, 4)
    footprints = np.empty((0, 4))
    buildings = manifest.get("buildings", {}).get("file")
    if buildings and (build / buildings).is_file():
        records = json.loads((build / buildings).read_text())
        records = records.get("buildings", records) if isinstance(records, dict) else records
        footprints = np.array([(record["east_m"], record["north_m"], 0,
                                max(math.hypot(x - record["east_m"], y - record["north_m"]) for x, y in record["rings"][0]))
                               for record in records if record.get("rings")], dtype=float).reshape(-1, 4)
    reach = min(SPAWN_REACH_M, manifest["tile"]["size_m"] / 2 - 30)
    # Open and level first; in a wood or on a hillside, the best there is: a gap between trunks, a gentle slope.
    for clear_m, level_m in ((15.0, SPAWN_LEVEL_M), (8.0, 0.6), (4.0, 1.5)):
        grid = _off_the_plants(_open_ground(reach, 5.0, trees, footprints, clear_m), manifest, build)
        for east, north in sorted(grid.tolist(), key=lambda spot: math.hypot(*spot)):
            row, column = round((east - west) / quad), round((north - south) / quad)
            around = up[max(row - 6, 0):row + 7, max(column - 6, 0):column + 7]
            if around.size and np.ptp(around) <= level_m:
                return {"north_m": round(north, 2), "east_m": round(east, 2), "up_m": round(float(up[row, column]), 2)}
    # Steep everywhere: the gentlest open spot, nearer the middle when two are alike.
    best = None
    for east, north in _off_the_plants(_open_ground(reach, 5.0, trees, footprints, 4.0), manifest, build).tolist():
        row, column = round((east - west) / quad), round((north - south) / quad)
        around = up[max(row - 6, 0):row + 7, max(column - 6, 0):column + 7]
        if around.size and 0 <= row < up.shape[0] and 0 <= column < up.shape[1]:
            score = (round(float(np.ptp(around)), 1), math.hypot(east, north))
            if best is None or score < best[0]:
                best = (score, {"north_m": round(north, 2), "east_m": round(east, 2), "up_m": round(float(up[row, column]), 2)})
    return best[1] if best else None


def plan(manifest: dict, build: Path) -> list[dict]:
    side = manifest["tile"]["size_m"]
    half = side / 2
    reach = half - 30
    rng = np.random.default_rng(manifest.get("seed") or 0)
    views = [_view("high-overview", "high", 0, 0, side * 0.75, 0, -89.9, 70)]
    for index, bearing in enumerate((45, 135, 225, 315)):
        views.append(_looking_at(f"high-oblique-{index + 1}", "high", (0, 0), half * 0.9, bearing, 140, -24))
    for index, bearing in enumerate((0, 90, 180, 270)):
        east, north = half * 0.45 * math.sin(math.radians(bearing)), half * 0.45 * math.cos(math.radians(bearing))
        views.append(_view(f"low-flight-{index + 1}", "low", east, north, 22, bearing + 100, -12))

    trees = np.empty((0, 4))
    if manifest.get("trees", {}).get("file") and (build / manifest["trees"]["file"]).is_file():
        table = json.loads((build / manifest["trees"]["file"]).read_text())
        rows = [(row[0], row[1], row[2], row[3]) for row in table["trees"] if abs(row[0]) < reach and abs(row[1]) < reach]
        trees = np.array(rows, dtype=float).reshape(-1, 4)
    tall = trees[trees[:, 2] > 8] if len(trees) else trees
    for index, tree in enumerate(_spread(tall, 3, rng)):
        # From the south, with the sun behind the camera for most of the day.
        views.append(_looking_at(f"eye-trees-{index + 1}", "eye", (tree[0], tree[1]), max(14.0, tree[2] * 1.4), 180, EYE_M, 8))
    for index, tree in enumerate(_spread(tall, 2, np.random.default_rng(1 + int(rng.integers(1 << 30))))):
        views.append(_looking_at(f"close-trunk-{index + 1}", "close", (tree[0], tree[1]), 3.0, 200, 1.2, 10))

    buildings = manifest.get("buildings", {}).get("file")
    footprints = np.empty((0, 4))
    if buildings and (build / buildings).is_file():
        records = json.loads((build / buildings).read_text())
        records = records.get("buildings", records) if isinstance(records, dict) else records
        # Centre, height, and the radius of a circle that holds the whole footprint.
        footprints = np.array([(record["east_m"], record["north_m"], record.get("height_m") or 6,
                                max(math.hypot(x - record["east_m"], y - record["north_m"]) for x, y in record["rings"][0]))
                               for record in records if record.get("rings")], dtype=float).reshape(-1, 4)
        inside = footprints[(np.abs(footprints[:, 0]) < reach) & (np.abs(footprints[:, 1]) < reach)]
        for index, building in enumerate(_spread(inside, 3, rng)):
            distance = 18 + building[3] + building[2]
            # From the south if that spot is in the open; otherwise the first bearing that is. A camera standing in
            # the building next door photographs its inside.
            for bearing in (160, 200, 120, 240, 80, 280, 20, 340):
                east = building[0] + distance * math.sin(math.radians(bearing))
                north = building[1] + distance * math.cos(math.radians(bearing))
                if (np.hypot(east - footprints[:, 0], north - footprints[:, 1]) > footprints[:, 3] + 3).all():
                    views.append(_looking_at(f"eye-building-{index + 1}", "eye", (building[0], building[1]),
                                             distance, bearing, EYE_M, 6))
                    break

    step = 13.0 if manifest.get("dryland") else 40.0  # among bushes the open spots are small
    grid = _off_the_plants(_open_ground(reach, step, trees, footprints), manifest, build)
    for index, spot in enumerate(_spread(grid, 3, rng)):
        views.append(_view(f"eye-open-{index + 1}", "eye", spot[0], spot[1], EYE_M, 20 + 120 * index, -2))
        views.append(_view(f"close-ground-{index + 1}", "close", spot[0], spot[1], CLOSE_M, 20 + 120 * index, -18))
    # The same eye-level view under other conditions, last, so the views above keep the light the build fitted.
    subject = next((view for view in views if view["name"].startswith("eye-trees")), None) or next(
        view for view in reversed(views) if view["level"] == "eye")
    for name, conditions in CONDITIONS:
        views.append(subject | {"name": f"conditions-{name}", "level": "conditions", "conditions": conditions})
    return views


def write_plan(manifest: dict, build: Path, target: Path) -> Path:
    geo = manifest["georeference"]
    target.write_text(json.dumps({
        "grid_yaw_deg": geo.get("true_north_from_grid_north_deg", 0.0),
        "resolution": [1920, 1080],
        "views": plan(manifest, build),
    }, indent="\t") + "\n")
    return target


def write_world_plan(world: dict, centre_manifest: dict, centre_build: Path, target: Path) -> Path:
    """The plan for a map of many tiles: the standard views in its middle tile, and the whole map from above.

    The editor shows only the far stand-ins until tiles are loaded, so the plan lists the tiles and how near a
    view must be to one for it to be loaded before the frame is taken.
    """
    middle = world["tiles"][0]
    north_m, east_m = middle["offset_cm"][0] / 100, middle["offset_cm"][1] / 100
    views = []
    for view in plan(centre_manifest, centre_build):
        views.append(view | {"east_m": view["east_m"] + east_m, "north_m": view["north_m"] + north_m})
    side = world["tile"]["world_size_m"]
    # From under the cloud base, with as wide a lens as it takes to see the edges (or as wide as lenses go).
    height = min(side * 0.8, OVERVIEW_CEILING_M)
    lens = min(max(70.0, 2 * math.degrees(math.atan(side * 0.56 / height))), 120.0)
    whole = [_view("world-overview", "world", 0, 0, height, 0, -89.9, lens)]
    for index, bearing in enumerate((45, 135, 225, 315)):
        whole.append(_looking_at(f"world-oblique-{index + 1}", "world", (0, 0), side * 0.55, bearing, 450, -20))
    # A walk outwards from the middle along the ground, to see tiles meet.
    for index, bearing in enumerate((90, 0)):
        east = east_m + (world["tile"]["size_m"] / 2 - 20) * math.sin(math.radians(bearing))
        north = north_m + (world["tile"]["size_m"] / 2 - 20) * math.cos(math.radians(bearing))
        whole.append(_view(f"world-seam-{index + 1}", "world", east, north, 12, bearing, -10))
    first_conditions = next((i for i, view in enumerate(views) if view["level"] == "conditions"), len(views))
    views[first_conditions:first_conditions] = whole
    target.write_text(json.dumps({
        "grid_yaw_deg": world["georeference"].get("true_north_from_grid_north_deg", 0.0),
        "resolution": [1920, 1080],
        "tile_cm": world["tile"]["size_m"] * 100,
        "load_cm": 35000,
        "tiles": [{"id": tile["id"], "level": tile["level"], "offset_cm": tile["offset_cm"]} for tile in world["tiles"]],
        "views": views,
    }, indent="\t") + "\n")
    return target


def contact_sheet(frames: Path, target: Path, columns: int = 4, width: int = 640) -> Path:
    """Every frame on one image, grouped by viewing level and labelled, for a quick look at a whole build."""
    from PIL import Image, ImageDraw

    order = {level: index for index, level in enumerate(LEVELS)}
    named = []
    for record in sorted(frames.glob("*.json")):
        if record.name == "complete.json" or not record.with_suffix(".png").is_file():
            continue
        view = json.loads(record.read_text())
        named.append((order.get(view.get("level"), 9), view["name"], record.with_suffix(".png")))
    named.sort()
    if not named:
        raise FileNotFoundError(f"no frames in {frames}")
    height = width * 9 // 16
    rows = math.ceil(len(named) / columns)
    sheet = Image.new("RGB", (columns * width, rows * height), "black")
    draw = ImageDraw.Draw(sheet)
    for index, (_, name, path) in enumerate(named):
        with Image.open(path) as frame:
            tile = frame.convert("RGB").resize((width, height), Image.LANCZOS)
        left, top = index % columns * width, index // columns * height
        sheet.paste(tile, (left, top))
        draw.rectangle((left, top, left + 8 + 7 * len(name), top + 16), fill="black")
        draw.text((left + 4, top + 2), name, fill="white")
    sheet.save(target, quality=88)
    return target
