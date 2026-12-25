"""Stage 0: a point on the map becomes a site description."""

import json

import pytest

from envgen import resolve
from envgen.acquire import _fetch
from envgen.site import load_site


def test_the_utm_zone_follows_the_longitude():
    assert resolve.utm_crs(39.0, -98.35) == "EPSG:32614"
    assert resolve.utm_crs(45.0, -122.6) == "EPSG:32610"
    assert resolve.utm_crs(-33.0, 151.0) == "EPSG:32756"


def test_a_tile_side_is_a_whole_number_of_landscape_components():
    assert resolve.tile_side(1000) == 1008
    assert resolve.tile_side(500) == 504
    assert resolve.tile_side(10) == 63


def test_the_canopy_tile_key_is_the_web_mercator_tile_at_zoom_nine():
    # Tile x=126, y=195 at zoom 9 holds this point; its key interleaves the two, most significant bit first.
    assert resolve.quadkey(37.95, -91.77) == "023111303"
    assert len(resolve.quadkey(47.0, -122.0)) == 9


def test_imagery_is_the_newest_dated_frame_over_the_point():
    def catalogue(url, **_):
        return json.dumps({"features": [
            {"attributes": {"Name": "old", "Year": 2020, "acquisition_date": 1593561600000, "resolution_value": 0.6}},
            {"attributes": {"Name": "new", "Year": 2022, "acquisition_date": 1655510400000, "resolution_value": 0.3}},
        ]}).encode()

    found = resolve.find_imagery(39.0, -98.35, get=catalogue)

    assert found["date"].startswith("2022-06-18")
    assert found["request_spacing_m"] == 0.3
    assert found["bands"]["nir"] == 4


def test_a_point_with_no_frame_is_outside_coverage():
    with pytest.raises(resolve.ResolveError, match="outside"):
        resolve.find_imagery(39.0, -98.35, get=lambda url, **_: b'{"features": []}')


def test_a_point_outside_the_country_is_refused_before_anything_is_fetched(tmp_path):
    with pytest.raises(resolve.ResolveError, match="outside the contiguous United States"):
        resolve.resolve(51.5, -0.1, 1008, "london", tmp_path, target_date="2030-06")


def test_buildings_keep_their_tagged_heights_and_what_they_are(tmp_path):
    def server(url, data=None, timeout=None, attempts=1):
        ring = [{"lon": -98.0, "lat": 39.0}, {"lon": -98.0, "lat": 39.001}, {"lon": -97.999, "lat": 39.001}, {"lon": -98.0, "lat": 39.0}]
        return json.dumps({"elements": [
            {"id": 1, "geometry": ring, "tags": {"building": "school", "height": "9.5 m", "amenity": "school"}},
            {"id": 2, "geometry": ring, "tags": {"building": "house", "building:levels": "2"}},
            {"id": 3, "geometry": ring[:2], "tags": {"building": "yes"}},
        ]}).encode()

    record = resolve.fetch_buildings((-98.01, 38.99, -97.99, 39.01), tmp_path / "buildings.geojson", get=server)

    features = json.loads((tmp_path / "buildings.geojson").read_text())["features"]
    assert record["path"] == "buildings.geojson"
    assert [feature["properties"].get("height_m") for feature in features] == [9.5, None]
    assert features[0]["properties"]["amenity"] == "school"
    assert features[1]["properties"]["num_floors"] == 2.0


def test_a_resolved_site_loads_as_a_site(tmp_path, monkeypatch):
    monkeypatch.setattr(resolve, "find_imagery", lambda lat, lon: {
        "kind": "arcgis_imageserver", "endpoint": resolve.NAIP, "request_spacing_m": 0.6,
        "bands": {"red": 1, "green": 2, "blue": 3, "nir": 4}, "date": "2030-06-15 (frame x)", "license": "public domain",
    })
    monkeypatch.setattr(resolve, "find_lidar", lambda lat, lon, cache: None)
    monkeypatch.setattr(resolve, "find_canopy", lambda lat, lon: None)
    lines = []

    path = resolve.resolve(39.0, -98.35, 1000, "plains", tmp_path, target_date="2030-06-01", layers=frozenset(), log=lines.append)

    site = load_site(path)
    assert site.tile.size_m == 1008
    assert site.context_size_m == 4032
    assert site.crs == "EPSG:32614"
    assert site.lidar is None and site.buildings is None
    assert any(line.startswith("lidar: left out") for line in lines)


def test_an_image_service_that_times_out_is_asked_again(monkeypatch):
    answers = [OSError("timed out"), OSError("504"), b"II*\x00rest"]

    class Response:
        def __init__(self, body):
            self.body = body

        def __enter__(self):
            return self

        def __exit__(self, *_):
            return False

        def read(self):
            return self.body

    def urlopen(request, timeout):
        answer = answers.pop(0)
        if isinstance(answer, Exception):
            raise answer
        return Response(answer)

    monkeypatch.setattr("envgen.acquire.urllib.request.urlopen", urlopen)
    waits = []

    assert _fetch("https://example.com/export", sleep=waits.append) == b"II*\x00rest"
    assert waits == [5.0, 10.0]


def test_no_canopy_tile_is_no_coverage_but_a_dropped_connection_is_an_error():
    import urllib.error

    def refuse(error):
        def get(url, **kwargs):
            assert kwargs["method"] == "HEAD"
            raise error
        return get

    assert resolve.find_canopy(38.0, -90.0, get=refuse(urllib.error.HTTPError("u", 404, "missing", None, None))) is None
    with pytest.raises(OSError):
        resolve.find_canopy(38.0, -90.0, get=refuse(urllib.error.URLError("connection reset")))
    assert resolve.find_canopy(38.0, -90.0, get=lambda url, **kwargs: b"")["kind"] == "cog"
