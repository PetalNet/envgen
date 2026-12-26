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

import numpy as np
from pyproj import Transformer

from .acquire import USER_AGENT

ELEVATION = "https://elevation.nationalmap.gov/arcgis/rest/services/3DEPElevation/ImageServer"
NAIP = "https://imagery.nationalmap.gov/arcgis/rest/services/USGSNAIPPlus/ImageServer"
LIDAR_INDEX = "https://raw.githubusercontent.com/hobuinc/usgs-lidar/master/boundaries/resources.geojson"
CANOPY = "https://dataforgood-fb-data.s3.amazonaws.com/forests/v1/alsgedi_global_v6_float/chm/{quadkey}.tif"
STRUCTURES = "https://services2.arcgis.com/FiaPA4ga0iQKduv3/arcgis/rest/services/USA_Structures_View/FeatureServer/0"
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
MAX_TILE_M = 1008.0
# What a resolve finds; a site resolved by an earlier version is resolved again. 2: the growing season's greenness.
VERSION = 6
# The coarse surround is this many times the tile's side.
CONTEXT_FACTOR = 4

PRESETS = {"field": 504.0, "site": 1008.0, "district": 4032.0, "region": 10080.0}


class ResolveError(RuntimeError):
    """The point cannot be turned into a site: it is outside coverage, or a required source is missing."""


def _get(url: str, *, data: bytes | None = None, timeout: float = 120, attempts: int = 5,
         method: str | None = None) -> bytes:
    """Fetch, asking again with a growing wait when a public service times out or refuses under load."""
    import time

    for attempt in range(attempts):
        request = urllib.request.Request(url, data=data, headers={"User-Agent": USER_AGENT}, method=method)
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


def season_date(lat: float, lon: float, today: date | None = None, get=_get) -> str:
    """The most recent month, YYYY-MM, that matches the season the aerial photo over the point was flown in.

    The default look of a map: the ground, the trees and the light all belong to the photo's season, whatever the
    month the build happens to run in. Seasons and weather stay the user's to change in the built map.
    """
    today = today or date.today()
    month = int(find_imagery(lat, lon, get)["date"][5:7])
    return f"{today.year if month <= today.month else today.year - 1}-{month:02d}"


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
    try:
        get(url, method="HEAD", timeout=60)
    except OSError as error:
        # Only the bucket's own answer means there is no tile; a dropped connection means nobody looked.
        if getattr(error, "code", None) in (403, 404):
            return None
        raise
    return {
        "kind": "cog",
        "url": f"/vsicurl/{url}",
        "license": "Meta and WRI High Resolution Canopy Height, CC BY 4.0",
        "date": "model output from 2009-2020 satellite imagery; this tile's acquisition date not checked",
        "attribution": "Meta and World Resources Institute, High Resolution Canopy Height Maps",
        "license_url": "https://creativecommons.org/licenses/by/4.0/",
    }


# A building this small with no stated use is taken for a house or its outbuilding. Hand-set: larger than nearly
# every detached house, smaller than nearly every school, store or hall.
HOUSE_MAX_M2 = 450.0


def is_private_home(occupancy: str | None, area_m2: float | None) -> bool:
    """Whether a building is treated as someone's home: built to look real, never as a copy of the real one.

    Anything residential is private. So is anything house-sized whose use is not stated: a mistake in sorting
    then errs toward anonymising.
    """
    if occupancy and occupancy.lower() == "residential":
        return True
    known_public = occupancy and occupancy.lower() not in ("unclassified", "")
    return not known_public and (area_m2 is None or area_m2 < HOUSE_MAX_M2)


def fetch_structures(bounds_ll: tuple[float, float, float, float], target: Path, get=_get) -> dict | None:
    """Building outlines with their use, from the national structures inventory, as WGS84 GeoJSON.

    Each feature says what the building is used for and whether it is a private home, which decides how it is
    built: public and large buildings follow their real shape, homes are generated.
    """
    features, offset = [], 0
    while True:
        query = urllib.parse.urlencode({
            "where": "1=1", "geometry": ",".join(f"{value:.6f}" for value in bounds_ll),
            "geometryType": "esriGeometryEnvelope", "inSR": 4326, "spatialRel": "esriSpatialRelIntersects",
            "outSR": 4326, "outFields": "OCC_CLS,PRIM_OCC,HEIGHT,SQMETERS,IMAGE_DATE", "f": "geojson",
            "resultOffset": offset, "resultRecordCount": 2000,
        })
        page = json.loads(get(f"{STRUCTURES}/query?{query}"))
        if "error" in page:
            raise ResolveError(f"the structures service refused the query: {page['error']}")
        for feature in page.get("features", []):
            geometry, raw = feature.get("geometry"), feature.get("properties") or {}
            if not geometry or geometry["type"] not in ("Polygon", "MultiPolygon"):
                continue
            properties = {
                "dataset": "USA Structures",
                "occupancy": raw.get("OCC_CLS"),
                "use": raw.get("PRIM_OCC"),
                "private_home": is_private_home(raw.get("OCC_CLS"), raw.get("SQMETERS")),
            }
            if isinstance(raw.get("HEIGHT"), (int, float)) and raw["HEIGHT"] > 0:
                properties["height_m"] = float(raw["HEIGHT"])
            features.append({"type": "Feature", "properties": properties, "geometry": geometry})
        if not page.get("properties", {}).get("exceededTransferLimit") and not page.get("exceededTransferLimit"):
            break
        offset += len(page.get("features", []))
        if not page.get("features"):
            break
    if not features:
        return None
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps({"type": "FeatureCollection", "features": features}, separators=(",", ":")))
    return {
        "kind": "file",
        "path": target.name,
        "license": "USA Structures, FEMA and Oak Ridge National Laboratory, public domain",
        "date": f"inventory as served on {date.today().isoformat()}; outlines traced from imagery of varying dates",
        "attribution": "Oak Ridge National Laboratory; FEMA Geospatial Response Office",
        "license_url": "https://gis-fema.hub.arcgis.com/pages/usa-structures",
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


def fetch_roads(crs: str, west: float, south: float, side: float, target: Path, get=_get) -> dict | None:
    """Roads, parking areas and mapped street lamps from OpenStreetMap, as a streetscape inventory for the tile."""
    from . import roads
    from .site import Tile

    tile = Tile(west, south, QUAD_M, round(side / QUAD_M))
    osm = overpass(roads.overpass_query(tile, crs), get)
    if "runtime error" in osm.get("remark", ""):
        raise ResolveError(f"Overpass: {osm['remark']}")
    found, summary = roads.inventory(osm, tile, crs)
    if not found.get("features"):
        return None
    target.write_text(json.dumps(found, separators=(",", ":")) + "\n")
    return {
        "kind": "file",
        "path": target.name,
        "license": "ODbL 1.0, attribution OpenStreetMap contributors; applicable database share-alike",
        "date": f"database of {date.today().isoformat()}, not capture date; {len(found['features'])} surfaces",
        "attribution": "OpenStreetMap contributors",
        "license_url": "https://www.openstreetmap.org/copyright",
    }


VEGETATION = "https://lfps.usgs.gov/arcgis/rest/services/Landfire_LF2024/LF2024_{}_CONUS/ImageServer/exportImage"
VEGETATION_CELL_M = 10.0


def fetch_vegetation(crs: str, centre: tuple[float, float], half: float, target: Path, get=_get) -> dict | None:
    """The plant community and its cover around a point: LANDFIRE's type and cover codes, as two bands of one raster."""
    import rasterio
    from rasterio.io import MemoryFile

    from .dryland import CODES

    cells = 2 * math.ceil(half / VEGETATION_CELL_M)
    reach = cells * VEGETATION_CELL_M / 2
    west, south, east, north = centre[0] - reach, centre[1] - reach, centre[0] + reach, centre[1] + reach
    code = crs.split(":")[1]
    bands = []
    for product in ("EVT", "EVC"):
        query = {"bbox": f"{west},{south},{east},{north}", "bboxSR": code, "imageSR": code, "size": f"{cells},{cells}",
                 "format": "tiff", "pixelType": "S16", "interpolation": "RSP_NearestNeighbor", "f": "image"}
        with MemoryFile(get(VEGETATION.format(product) + "?" + urllib.parse.urlencode(query))) as held, held.open() as source:
            bands.append(source.read(1))
    if not np.isin(bands[0], list(CODES)).any():
        return None  # nowhere dry: the trees and turf every map has serve this one
    with rasterio.open(target, "w", driver="GTiff", width=cells, height=cells, count=2, dtype="int16", crs=crs,
                       transform=rasterio.transform.from_origin(west, north, VEGETATION_CELL_M, VEGETATION_CELL_M)) as out:
        out.write(np.stack(bands).astype(np.int16))
    return {"kind": "file", "path": target.name, "license": "LANDFIRE LF2024, USGS and USDA Forest Service, public domain",
            "date": "LANDFIRE 2024 existing vegetation type and cover", "attribution": "LANDFIRE, U.S. Geological Survey and USDA Forest Service",
            "license_url": "https://www.landfire.gov/"}


def resolve(
    lat: float, lon: float, size_m: float, name: str, out: Path, *, target_date: str, seed: int = 1,
    cache: Path | None = None, layers: frozenset[str] = frozenset({"buildings", "reflectance", "roads"}), log=print,
    frame: tuple[str, float, float] | None = None, surround: bool = True,
) -> Path:
    """Write `out/site.json` for a square of `size_m` centred on the point, and return its path.

    `frame` is (crs, easting, northing) for a tile of a larger map: every tile of one map shares one projection
    and one grid, so their edges meet. Such a tile has no `surround`; the map it belongs to supplies the distance.
    """
    if not (24.0 <= lat <= 50.0 and -125.5 <= lon <= -66.0):
        raise ResolveError(f"{lat}, {lon} is outside the contiguous United States, the area the sources cover")
    side = tile_side(size_m)
    if side > MAX_TILE_M:
        raise ResolveError(f"a {side:.0f} m map is more than one tile ({MAX_TILE_M:.0f} m); use `envgen build`, which tiles it")
    out.mkdir(parents=True, exist_ok=True)
    cache = cache or out / "cache"
    if frame:
        crs, east, north = frame
    else:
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
    optional("vegetation", lambda: fetch_vegetation(
        crs, (east, north), half * (CONTEXT_FACTOR if surround else 1.0), out / "vegetation.tif"))
    if "reflectance" in layers:
        from .reflectance import fetch_reflectance

        optional("reflectance", lambda: fetch_reflectance(crs, (east, north), half, target_date[:7], out / "reflectance.tif"))
    if "buildings" in layers and ("lidar" in sources or "canopy_height" in sources):
        reach = half * (CONTEXT_FACTOR if surround else 1.0) + (0.0 if surround else 30.0)
        to_ll = Transformer.from_crs(crs, 4326, always_xy=True)
        west, south = to_ll.transform(east - reach, north - reach)
        east_ll, north_ll = to_ll.transform(east + reach, north + reach)
        bounds_ll = (west, south, east_ll, north_ll)
        optional("buildings", lambda: fetch_structures(bounds_ll, out / "buildings.geojson"))
        if "buildings" not in sources:
            optional("buildings", lambda: fetch_buildings(bounds_ll, out / "buildings.geojson"))
    if "roads" in layers:
        optional("streetscape", lambda: fetch_roads(crs, east - half, north - half, side, out / "roads.json"))
    site = {
        "schema_version": 1,
        "site_id": name,
        "crs": crs,
        "boundary": boundary,
        "tile": {"size_m": side, "quad_m": QUAD_M},
        "target_date": target_date[:7],
        "seed": seed,
        "vertical_datum": "NAVD88 metres (GEOID18), as served by USGS 3DEP",
        "sources": sources,
    }
    if surround:
        site["context"] = {"size_m": side * CONTEXT_FACTOR}
    path = out / "site.json"
    path.write_text(json.dumps(site, indent="\t") + "\n")
    return path
