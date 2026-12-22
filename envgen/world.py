"""A map larger than one tile: a grid of tiles that share one projection, one grid and one origin.

Each tile is built as its own level, exactly as a single-tile map is, and the world level holds what they share:
the sky, the live conditions, the site record, and one far stand-in per tile. At run time only the tiles near a
viewer are loaded; the stand-ins show the rest.
"""

from __future__ import annotations

import json
import math
from pathlib import Path

import numpy as np
from PIL import Image
from pyproj import Transformer

from . import frame
from .resolve import ResolveError, utm_crs

TILE_M = 1008.0
# One stand-in vertex every 8 m and one colour pixel every 2 m: what a tile is from a kilometre away.
PROXY_VERTICES = 127
PROXY_PIXELS = 504
# The far tree mass stands at this share of its measured height, since a crown is not a solid block.
CANOPY_FILL = 0.6
CANOPY_LINEAR_RGB = (0.035, 0.055, 0.022)
MAX_TILES = 400


def layout(lat: float, lon: float, size_m: float) -> dict:
    """The tiles of a square map of at least `size_m` centred on the point, row 0 at the south, column 0 west."""
    if not (24.0 <= lat <= 50.0 and -125.5 <= lon <= -66.0):
        raise ResolveError(f"{lat}, {lon} is outside the contiguous United States, the area the sources cover")
    count = max(2, math.ceil(size_m / TILE_M - 1e-9))
    if count * count > MAX_TILES:
        raise ResolveError(f"a {size_m:.0f} m map is {count * count} tiles; the most one map holds is {MAX_TILES}")
    crs = utm_crs(lat, lon)
    east, north = (round(value) for value in Transformer.from_crs(4326, crs, always_xy=True).transform(lon, lat))
    tiles = []
    for row in range(count):
        for column in range(count):
            tiles.append({
                "id": f"r{row:02d}c{column:02d}", "row": row, "column": column,
                "east_m": east + (column - (count - 1) / 2) * TILE_M,
                "north_m": north + (row - (count - 1) / 2) * TILE_M,
            })
    return {"crs": crs, "east_m": east, "north_m": north, "tile_m": TILE_M, "count": count,
            "size_m": count * TILE_M, "tiles": tiles}


def nearest_first(plan: dict) -> list[dict]:
    """The tiles from the centre outwards, so a map that is stopped early is whole around its middle."""
    return sorted(plan["tiles"], key=lambda tile: (
        math.hypot(tile["east_m"] - plan["east_m"], tile["north_m"] - plan["north_m"]), tile["id"]))


def write_proxy(build_dir: Path) -> dict:
    """Write a tile's far stand-in beside its build: a coarse height grid and a colour image, trees included."""
    manifest = json.loads((build_dir / "build.json").read_text())
    surface = manifest["landscape"]
    heights = np.asarray(Image.open(build_dir / surface["heightmap"]), dtype=np.uint16)
    # Unreal layout is [east, north]; the stand-in is north-up, row 0 at the north edge.
    up_m = ((heights.astype(np.float64) - frame.HEIGHT_MID) * surface["scale"][2] / frame.STEPS_PER_SCALE_UNIT
            + surface["location_cm"][2]) / 100.0
    north_up = np.swapaxes(up_m, 0, 1)[::-1]
    step = (north_up.shape[0] - 1) / (PROXY_VERTICES - 1)
    index = np.rint(np.arange(PROXY_VERTICES) * step).astype(int)
    ground = north_up[np.ix_(index, index)]

    colour = np.asarray(Image.open(build_dir / manifest["macro_colour"]["file"]).convert("RGB").resize(
        (PROXY_PIXELS, PROXY_PIXELS), Image.BILINEAR), dtype=np.float32) / 255.0
    canopy_top = np.zeros_like(ground)
    cover = manifest.get("cover")
    if cover and (build_dir / cover["height"]).is_file():
        import rasterio

        with rasterio.open(build_dir / cover["height"]) as source:
            canopy = np.nan_to_num(source.read(1).astype(np.float32), nan=0.0)
        tall = np.asarray(Image.fromarray(canopy).resize((PROXY_PIXELS, PROXY_PIXELS), Image.BILINEAR))
        share = np.clip((tall - cover.get("cutoff_m", 2.0)) / 4.0, 0.0, 1.0)[..., None]
        # The image is sRGB-encoded albedo; the canopy colour is given linear.
        green = np.asarray(CANOPY_LINEAR_RGB, dtype=np.float32) ** (1 / 2.2)
        # Sunlit and shaded crowns, so a far wood is not one flat green.
        rng = np.random.default_rng(manifest["seed"])
        mottle = np.asarray(Image.fromarray(rng.uniform(0.75, 1.25, (63, 63)).astype(np.float32)).resize(
            (PROXY_PIXELS, PROXY_PIXELS), Image.BICUBIC))[..., None]
        colour = colour * (1 - share) + np.clip(green * mottle, 0, 1) * share
        coarse = np.asarray(Image.fromarray(canopy).resize((PROXY_VERTICES, PROXY_VERTICES), Image.BILINEAR))
        canopy_top = np.where(coarse > cover.get("cutoff_m", 2.0), coarse * CANOPY_FILL, 0.0)

    top = ground + canopy_top
    low, high = float(top.min()), float(top.max())
    span = max(high - low, 0.01)
    Image.fromarray(np.rint((top - low) / span * 65535).astype(np.uint16)).save(build_dir / "proxy_height.png")
    Image.fromarray(np.rint(np.clip(colour, 0, 1) * 255).astype(np.uint8)).save(build_dir / "proxy_colour.png")
    return {"height": "proxy_height.png", "colour": "proxy_colour.png", "vertices": PROXY_VERTICES,
            "low_m": low, "high_m": high}


def write_world(plan: dict, built: list[dict], name: str, path: Path) -> dict:
    """Write the world's manifest from the tiles that were built. Each entry of `built` is a tile of the plan
    with its `build` directory. Heights are metres above the world origin, which is the centre-most tile's."""
    if not built:
        raise ValueError("a world needs at least one built tile")
    first = json.loads((Path(built[0]["build"]) / "build.json").read_text())
    origin_height = first["georeference"]["origin_height_m"]
    to_ll = Transformer.from_crs(plan["crs"], 4326, always_xy=True)
    longitude, latitude = to_ll.transform(plan["east_m"], plan["north_m"])
    tiles, sources, restricted = [], {}, False
    for tile in built:
        build_dir = Path(tile["build"])
        manifest = json.loads((build_dir / "build.json").read_text())
        proxy = write_proxy(build_dir)
        lift = manifest["georeference"]["origin_height_m"] - origin_height
        tiles.append({
            "id": tile["id"],
            # X is grid north and Y grid east, as everywhere else.
            "offset_cm": [(tile["north_m"] - plan["north_m"]) * 100, (tile["east_m"] - plan["east_m"]) * 100, lift * 100],
            "level": f"/Game/EnvGen/Tiles/{tile['id']}/Tile",
            "proxy_height": str(build_dir / proxy["height"]), "proxy_colour": str(build_dir / proxy["colour"]),
            "proxy_vertices": proxy["vertices"], "proxy_low_m": proxy["low_m"], "proxy_high_m": proxy["high_m"],
        })
        restricted = restricted or bool(manifest.get("internal_only"))
        for role, source in manifest["sources"].items():
            sources.setdefault(role, source)
    world = {
        "schema_version": 1,
        "site_id": name,
        "target_date": first["target_date"],
        "seed": first["seed"],
        "georeference": first["georeference"] | {
            "origin_easting_m": plan["east_m"], "origin_northing_m": plan["north_m"],
            "origin_latitude_deg": latitude, "origin_longitude_deg": longitude, "origin_height_m": origin_height,
        },
        "tile": {"size_m": plan["tile_m"], "count": plan["count"], "world_size_m": plan["size_m"]},
        "lighting": first["lighting"],
        "stencil_classes": first["stencil_classes"],
        "sources": sources,
        "internal_only": restricted,
        "tiles": tiles,
        "tiles_planned": len(plan["tiles"]),
    }
    path.write_text(json.dumps(world, indent="\t") + "\n")
    return world
