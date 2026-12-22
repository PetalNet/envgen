"""Stage 0: turn a point on the map into a site description, with every source found from public data.

`resolve` writes `site.json` and the local source files beside it, so that `envgen build` needs nothing else. Each
role is found on its own. A role that no public source covers at this point is left out and reported: the build
then falls back to what it has, as it does for a hand-written site.

Nothing here is specific to one place. The sources are national (contiguous United States), and each is recorded
with its licence and date so the manifest can state them.
"""

from __future__ import annotations

import json
import math
import urllib.parse
import urllib.request
from datetime import date, datetime, timezone
from pathlib import Path

from pyproj import Transformer

from .acquire import USER_AGENT

ELEVATION = "https://elevation.nationalmap.gov/arcgis/rest/services/3DEPElevation/ImageServer"
NAIP = "https://imagery.nationalmap.gov/arcgis/rest/services/USGSNAIPPlus/ImageServer"
LIDAR_INDEX = "https://raw.githubusercontent.com/hobuinc/usgs-lidar/master/boundaries/resources.geojson"
CANOPY = "https://dataforgood-fb-data.s3.amazonaws.com/forests/v1/alsgedi_global_v6_float/chm/{quadkey}.tif"
# Public Overpass servers answer or refuse by load, so each is tried in turn.
OVERPASS = (
    "https://overpass-api.de/api/interpreter",
    "https://overpass.private.coffee/api/interpreter",
    "https://maps.mail.ru/osm/tools/overpass/api/interpreter",
)

# One Landscape component is 126 quads; at half a metre that is 63 m, the step a tile's side moves in.
QUAD_M = 0.5
STEP_M = 63.0
# One Landscape holds a tile up to this side at half a metre. Larger maps are several tiles.
MAX_TILE_M = 2016.0
# The coarse surround is this many times the tile's side.
CONTEXT_FACTOR = 4

PRESETS = {"field": 504.0, "site": 1008.0, "district": 4032.0, "region": 10080.0}


class ResolveError(RuntimeError):
    """The point cannot be turned into a site: it is outside coverage, or a required source is missing."""


def _get(url: str, *, data: bytes | None = None, timeout: float = 120, attempts: int = 5) -> bytes:
    """Fetch, asking again with a growing wait when a public service times out or refuses under load."""
    import time

    for attempt in range(attempts):
        request = urllib.request.Request(url, data=data, headers={"User-Agent": USER_AGENT})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.read()
        except OSError as error:
            # A refusal the request itself caused is the same next time.
            if attempt == attempts - 1 or getattr(error, "code", 500) in (400, 401, 403, 404):
                raise
            time.sleep(5 * 2**attempt)
    raise AssertionError("unreachable")


def utm_crs(lat: float, lon: float) -> str:
    """The UTM zone the point falls in, as an EPSG code: metres, and conformal enough over a site."""
    zone = int((lon + 180) // 6) + 1
    return f"EPSG:{(32600 if lat >= 0 else 32700) + zone}"


def tile_side(size_m: float) -> float:
    """The nearest side a Landscape can hold, at least one component."""
    return max(STEP_M, round(size_m / STEP_M) * STEP_M)


def quadkey(lat: float, lon: float, zoom: int = 9) -> str:
    """The Bing-style key of the web-mercator tile that holds the point; the canopy height tiles are named by it."""
    n = 1 << zoom
    x = min(n - 1, max(0, int((lon + 180) / 360 * n)))
    sin = math.sin(math.radians(lat))
    y = min(n - 1, max(0, int((0.5 - math.log((1 + sin) / (1 - sin)) / (4 * math.pi)) * n)))
    return "".join(str(((x >> bit) & 1) + 2 * ((y >> bit) & 1)) for bit in range(zoom - 1, -1, -1))


def find_imagery(lat: float, lon: float, get=_get) -> dict:
    """The newest NAIP frame over the point, from the national service's catalogue, with the day it was flown."""
    query = urllib.parse.urlencode({
        "geometry": f"{lon},{lat}", "geometryType": "esriGeometryPoint", "inSR": 4326,
        "spatialRel": "esriSpatialRelIntersects", "where": "acquisition_date IS NOT NULL",
        "outFields": "Name,Year,acquisition_date,resolution_value", "returnGeometry": "false", "f": "json",
    })
    frames = json.loads(get(f"{NAIP}/query?{query}")).get("features", [])
    if not frames:
        raise ResolveError("no NAIP frame covers this point: it is outside the contiguous United States")
    newest = max(frames, key=lambda frame: frame["attributes"]["acquisition_date"])["attributes"]
    flown = datetime.fromtimestamp(newest["acquisition_date"] / 1000, timezone.utc).date()
    return {
        "kind": "arcgis_imageserver",
        "endpoint": NAIP,
        "request_spacing_m": float(newest.get("resolution_value") or 0.6),
        "bands": {"red": 1, "green": 2, "blue": 3, "nir": 4},
        "date": f"{flown.isoformat()} (frame {newest['Name']})",
        "license": "USDA NAIP, public domain; preserve producer attribution",
        "attribution": "USDA Farm Production and Conservation Business Center, Geospatial Enterprise Operations",
        "license_url": "https://catalog.data.gov/dataset/national-agriculture-imagery-program-naip-imagery",
    }


def find_lidar(lat: float, lon: float, cache: Path, get=_get) -> dict | None:
    """The newest 3DEP point cloud whose published boundary holds the point, as an Entwine endpoint."""
    from shapely.geometry import Point, shape

    index = cache / "usgs-lidar-resources.geojson"
    if not index.is_file():
        index.parent.mkdir(parents=True, exist_ok=True)
        index.write_bytes(get(LIDAR_INDEX, timeout=300))
    point = Point(lon, lat)
    found = []
    for feature in json.loads(index.read_text())["features"]:
        west, south, east, north = shape(feature["geometry"]).bounds if "bbox" not in feature else feature["bbox"]
        if not (west <= lon <= east and south <= lat <= north):
            continue
        if shape(feature["geometry"]).contains(point):
            name = feature["properties"]["name"]
            years = [int(part) for part in name.replace("-", "_").split("_") if part.isdigit() and 1995 < int(part) < 2100]
            found.append((max(years, default=0), name, feature["properties"]["url"]))
    if not found:
        return None
    year, name, url = max(found)
    return {
        "kind": "ept",
        "endpoint": url.removesuffix("/ept.json"),
        "license": "USGS 3DEP lidar point cloud, public domain",
        "date": f"{year or 'unknown year'} (work unit {name}; flight day not published in the index)",
    }


def find_canopy(lat: float, lon: float, get=_get) -> dict | None:
    """The canopy height tile over the point, when the bucket has one."""
    url = CANOPY.format(quadkey=quadkey(lat, lon))
    request = urllib.request.Request(url, method="HEAD", headers={"User-Agent": USER_AGENT})
    try:
        with urllib.request.urlopen(request, timeout=60):
            pass
    except OSError:
        return None
    return {
        "kind": "cog",
        "url": f"/vsicurl/{url}",
        "license": "Meta and WRI High Resolution Canopy Height, CC BY 4.0",
        "date": "model output from 2009-2020 satellite imagery; this tile's acquisition date not checked",
        "attribution": "Meta and World Resources Institute, High Resolution Canopy Height Maps",
        "license_url": "https://creativecommons.org/licenses/by/4.0/",
    }


def overpass(query: str, get=_get, attempts: int = 3) -> dict:
    """Ask each public Overpass server in turn, a few times over, and return the first answer that parses."""
    import time

    failure: Exception | None = None
    for attempt in range(attempts):
        for server in OVERPASS:
            try:
                return json.loads(get(server, data=urllib.parse.urlencode({"data": query}).encode(), timeout=240, attempts=1))
            except (OSError, ValueError) as error:
                failure = error
        time.sleep(10 * (attempt + 1))
    raise ResolveError(f"no Overpass server answered: {failure}")


def fetch_buildings(bounds_ll: tuple[float, float, float, float], target: Path, get=_get) -> dict | None:
    """OpenStreetMap building outlines over the bounds as WGS84 GeoJSON, with `height_m` and `num_floors` where tagged."""
    west, south, east, north = bounds_ll
    query = f"[out:json][timeout:180];(way[building]({south},{west},{north},{east}););out tags geom;"
    found = overpass(query, get)
    features = []
    for way in found.get("elements", []):
        ring = [[node["lon"], node["lat"]] for node in way.get("geometry", [])]
        if len(ring) < 4 or ring[0] != ring[-1]:
            continue
        tags = way.get("tags", {})
        properties = {"dataset": "OpenStreetMap", "osm_id": way["id"], "building": tags.get("building")}
        for tag, key, per in (("height", "height_m", 1.0), ("building:levels", "num_floors", 1.0)):
            try:
                properties[key] = float(str(tags[tag]).split()[0]) * per
            except (KeyError, ValueError):
                pass
        for tag in ("amenity", "shop", "leisure", "office", "tourism", "religion", "man_made"):
            if tag in tags:
                properties[tag] = tags[tag]
        features.append({"type": "Feature", "properties": properties, "geometry": {"type": "Polygon", "coordinates": [ring]}})
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps({"type": "FeatureCollection", "features": features}, separators=(",", ":")))
    return {
        "kind": "file",
        "path": target.name,
        "license": "ODbL 1.0, attribution OpenStreetMap contributors; applicable database share-alike",
        "date": f"database of {date.today().isoformat()}, not capture date",
        "attribution": "OpenStreetMap contributors",
        "license_url": "https://www.openstreetmap.org/copyright",
    }


def resolve(
    lat: float, lon: float, size_m: float, name: str, out: Path, *, target_date: str, seed: int = 1,
    cache: Path | None = None, layers: frozenset[str] = frozenset({"buildings", "reflectance"}), log=print,
) -> Path:
    """Write `out/site.json` for a square of `size_m` centred on the point, and return its path."""
    if not (24.0 <= lat <= 50.0 and -125.5 <= lon <= -66.0):
        raise ResolveError(f"{lat}, {lon} is outside the contiguous United States, the area the sources cover")
    side = tile_side(size_m)
    if side > MAX_TILE_M:
        raise ResolveError(f"a {side:.0f} m map is more than one tile ({MAX_TILE_M:.0f} m); use `envgen build`, which tiles it")
    out.mkdir(parents=True, exist_ok=True)
    cache = cache or out / "cache"
    crs = utm_crs(lat, lon)
    east, north = Transformer.from_crs(4326, crs, always_xy=True).transform(lon, lat)
    east, north = round(east), round(north)
    half = side / 2
    boundary = [[east - half, north - half], [east + half, north - half], [east + half, north + half], [east - half, north + half]]
    sources: dict[str, dict] = {
        "elevation": {
            "kind": "arcgis_imageserver", "endpoint": ELEVATION, "request_spacing_m": 1.0,
            "license": "USGS 3DEP, public domain", "date": "seamless elevation; survey date varies under the site",
        },
        "imagery": find_imagery(lat, lon),
    }
    log(f"imagery: NAIP, {sources['imagery']['date']}")

    def optional(role: str, find) -> None:
        try:
            found = find()
        except Exception as error:  # a missing optional source never stops a build
            found, why = None, f"{type(error).__name__}: {error}"
        else:
            why = "no coverage at this point"
        if found:
            sources[role] = found
            log(f"{role}: {found['date']}")
        else:
            log(f"{role}: left out ({why})")

    optional("lidar", lambda: find_lidar(lat, lon, cache))
    optional("canopy_height", lambda: find_canopy(lat, lon))
    if "reflectance" in layers:
        from .reflectance import fetch_reflectance

        optional("reflectance", lambda: fetch_reflectance(crs, (east, north), half, target_date[:7], out / "reflectance.tif"))
    if "buildings" in layers and ("lidar" in sources or "canopy_height" in sources):
        reach = half * CONTEXT_FACTOR
        to_ll = Transformer.from_crs(crs, 4326, always_xy=True)
        west, south = to_ll.transform(east - reach, north - reach)
        east_ll, north_ll = to_ll.transform(east + reach, north + reach)
        optional("buildings", lambda: fetch_buildings((west, south, east_ll, north_ll), out / "buildings.geojson"))
    site = {
        "schema_version": 1,
        "site_id": name,
        "crs": crs,
        "boundary": boundary,
        "tile": {"size_m": side, "quad_m": QUAD_M},
        "target_date": target_date[:7],
        "seed": seed,
        "vertical_datum": "NAVD88 metres (GEOID18), as served by USGS 3DEP",
        "context": {"size_m": side * CONTEXT_FACTOR},
        "sources": sources,
    }
    path = out / "site.json"
    path.write_text(json.dumps(site, indent="\t") + "\n")
    return path
