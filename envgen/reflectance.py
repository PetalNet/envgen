"""Measured surface reflectance for a site from Sentinel-2 L2A, for `sources.reflectance`.

Reads the clear scenes of one month from the Earth Search STAC as windows of cloud-optimised GeoTIFFs (a few
megabytes), applies each band's published scale and offset, and writes the per-pixel median of the clear
observations as float32 reflectance (blue, green, red, nir) at 10 m on the scene's own grid.
"""

from __future__ import annotations

import calendar
import json
import urllib.request
from pathlib import Path

import numpy as np
import rasterio
from pyproj import Transformer
from rasterio.windows import from_bounds

STAC = "https://earth-search.aws.element84.com/v1/search"
BANDS = ("blue", "green", "red", "nir")
# Scene classification values that are ground seen clearly: vegetation, bare soil, water.
CLEAR = (4, 5, 6)
# A scene is used when this share of the window is clear. Hand-set.
CLEAR_SHARE = 0.9
# Around the tile, so the 10 m cells at its edge have neighbours.
MARGIN_M = 200.0


# The median of this many clear scenes is steady; more only costs requests. Hand-set.
MAX_SCENES = 5
# A scene the catalogue calls cloudier than this is not opened. Hand-set.
MAX_CLOUD_PERCENT = 40.0


def _candidates(items: list[dict], crs: str) -> list[dict]:
    """Scenes on the site's own grid, clearest first, without opening any of them."""
    def grid(item: dict) -> str | None:
        properties = item["properties"]
        code = properties.get("proj:code") or (f"EPSG:{properties['proj:epsg']}" if properties.get("proj:epsg") else None)
        return code

    kept = [item for item in items if grid(item) in (None, crs)
            and item["properties"].get("eo:cloud_cover", 0.0) <= MAX_CLOUD_PERCENT]
    return sorted(kept, key=lambda item: (item["properties"].get("eo:cloud_cover", 0.0), item["properties"]["datetime"]))


def _months(month: str):
    """The month asked for, then the same month in each of the three years before: seasons repeat, clouds do not."""
    year, number = (int(part) for part in month.split("-"))
    for back in range(4):
        yield year - back, number


def _search(lon: float, lat: float, year: int, month: int) -> list[dict]:
    last = calendar.monthrange(year, month)[1]
    query = {
        "collections": ["sentinel-2-c1-l2a"],
        "intersects": {"type": "Point", "coordinates": [lon, lat]},
        "datetime": f"{year}-{month:02d}-01T00:00:00Z/{year}-{month:02d}-{last}T23:59:59Z",
        "limit": 50,
    }
    request = urllib.request.Request(STAC, json.dumps(query).encode(), {"Content-Type": "application/json"})
    with urllib.request.urlopen(request, timeout=60) as response:
        return json.loads(response.read())["features"]


def fetch_reflectance(crs: str, centre: tuple[float, float], half_m: float, month: str, target: Path) -> dict | None:
    """Write the month's median clear reflectance over the square, and return its source record; None with no clear scene."""
    # Only headers and the window's blocks are read, and a stalled connection is dropped and asked again.
    with rasterio.Env(GDAL_DISABLE_READDIR_ON_OPEN="EMPTY_DIR", GDAL_HTTP_TIMEOUT="60", GDAL_HTTP_CONNECTTIMEOUT="20",
                      GDAL_HTTP_MAX_RETRY="4", GDAL_HTTP_RETRY_DELAY="5", CPL_VSIL_CURL_ALLOWED_EXTENSIONS=".tif"):
        return _fetch_reflectance(crs, centre, half_m, month, target)


def _fetch_reflectance(crs: str, centre: tuple[float, float], half_m: float, month: str, target: Path) -> dict | None:
    reach = half_m + MARGIN_M
    # Snapped to the 20 m grid of the scene classification, so both resolutions cut the same ground.
    bounds = tuple(20 * round(value / 20) for value in (centre[0] - reach, centre[1] - reach, centre[0] + reach, centre[1] + reach))
    lon, lat = Transformer.from_crs(crs, 4326, always_xy=True).transform(*centre)
    for year, number in _months(month):
        stack, used = [], []
        transform = grid = None
        for item in _candidates(_search(lon, lat, year, number), crs):
            if len(used) == MAX_SCENES:
                break
            assets = item["assets"]
            with rasterio.open("/vsicurl/" + assets["scl"]["href"]) as scl:
                # A point near a zone edge is also covered by the next zone's scenes; only this site's grid is read.
                if scl.crs.to_string() != crs:
                    continue
                classes = scl.read(1, window=from_bounds(*bounds, scl.transform).round_offsets().round_lengths())
            clear = np.isin(classes, CLEAR)
            if not clear.size or clear.mean() < CLEAR_SHARE:
                continue
            clear = np.kron(clear, np.ones((2, 2), dtype=bool))
            bands = []
            for name in BANDS:
                meta = assets[name].get("raster:bands", [{}])[0]
                with rasterio.open("/vsicurl/" + assets[name]["href"]) as source:
                    window = from_bounds(*bounds, source.transform).round_offsets().round_lengths()
                    numbers = source.read(1, window=window).astype(np.float32)
                    transform, grid = source.window_transform(window), source.crs
                value = numbers * meta.get("scale", 0.0001) + meta.get("offset", 0.0)
                value[(numbers == 0) | ~clear[: numbers.shape[0], : numbers.shape[1]]] = np.nan
                bands.append(value)
            stack.append(np.stack(bands))
            used.append(item["properties"]["datetime"][:10])
        if not stack:
            continue
        median = np.nanmedian(np.stack(stack), axis=0).astype(np.float32)
        target.parent.mkdir(parents=True, exist_ok=True)
        with rasterio.open(
            target, "w", driver="GTiff", width=median.shape[2], height=median.shape[1], count=4, dtype="float32",
            crs=grid, transform=transform, nodata=np.nan, compress="deflate",
        ) as file:
            file.write(median)
            for index, name in enumerate(BANDS):
                file.set_band_description(index + 1, name)
            file.update_tags(scenes=",".join(used), month=f"{year}-{number:02d}")
        return {
            "kind": "file",
            "path": target.name,
            "bands": {"blue": 1, "green": 2, "red": 3, "nir": 4},
            "license": "Copernicus Sentinel-2 L2A, free and open (Sentinel data legal notice)",
            "date": f"{year}-{number:02d}: per-pixel median of the clear scenes of {', '.join(used)}",
            "attribution": "Contains modified Copernicus Sentinel data",
            "license_url": "https://sentinels.copernicus.eu/documents/247904/690755/Sentinel_Data_Legal_Notice",
        }
    return None
