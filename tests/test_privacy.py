"""Private homes are generated, never copied."""

import numpy as np
from shapely.geometry import Polygon, box

from envgen import architecture, privacy

# An L-shaped house with a porch notch: the kind of outline that identifies one building.
HOUSE = Polygon([(100, 200), (114.3, 200), (114.3, 207.6), (108.1, 207.6), (108.1, 211.2), (100, 211.2)])
SCHOOL = box(300, 300, 380, 340)


def footprint(polygon, **tags):
    return {"polygon": polygon, "tags": tags, "id": "real-1"}


def test_a_home_is_replaced_by_a_rectangle_near_the_real_one_that_shares_no_corner_with_it():
    built, hidden = privacy.anonymise_footprints([footprint(HOUSE, private_home=True)], seed=3)

    outline = built[0]["polygon"]
    assert hidden == [HOUSE]
    assert len(outline.exterior.coords) == 5
    assert outline.centroid.distance(HOUSE.centroid) < 3.0
    assert 0.7 < outline.area / HOUSE.area < 1.4
    real_corners = np.asarray(HOUSE.exterior.coords)
    for corner in np.asarray(outline.exterior.coords):
        assert np.linalg.norm(real_corners - corner, axis=1).min() > 0.05
    assert built[0]["private"] and built[0]["id"].startswith("home-")
    assert built[0]["tags"] == {"dataset": "generated", "building": "house", "private_home": True}


def test_a_public_building_keeps_its_real_outline():
    item = footprint(SCHOOL, private_home=False, use="Education")

    built, hidden = privacy.anonymise_footprints([item], seed=3)

    assert built == [item] and hidden == []


def test_an_unlabelled_house_sized_building_is_treated_as_a_home_and_a_large_or_named_one_is_not():
    assert privacy.is_private({}, 180.0)
    assert privacy.is_private({"building": "house"}, 2000.0)
    assert not privacy.is_private({}, 1500.0)
    assert not privacy.is_private({"building": "school"}, 200.0)
    assert not privacy.is_private({"amenity": "library"}, 200.0)
    assert not privacy.is_private({"private_home": False}, 100.0)


def test_the_same_seed_gives_the_same_home_and_another_seed_a_different_one():
    def outline(seed):
        return privacy.anonymise_footprints([footprint(HOUSE, private_home=True)], seed)[0][0]["polygon"]

    assert outline(3).equals(outline(3))
    assert not outline(3).equals(outline(4))


def test_a_homes_measured_height_roof_and_colour_are_coarsened():
    built, _ = privacy.anonymise_footprints([footprint(HOUSE, private_home=True)], seed=3)
    outline = built[0]["polygon"]
    record = {
        "id": built[0]["id"], "dataset": "generated", "height_m": 7.43, "height_from": "lidar", "prior_height_m": 6.0,
        "roof_albedo": [0.31, 0.22, 0.2], "roof_forms": [{"kind": "dormer"}], "area_m2": outline.area,
        "rings": [list(map(list, outline.exterior.coords))], "roof_survey": {"status": "measured", "roof_shape": "hipped",
                                                                           "planes": [{"a": 0.4, "b": 0.1}]},
    }
    record["architecture"] = architecture.describe(record, built[0]["tags"]) | {
        "measured_roof": True, "roof_vertices": [[0, 0, 7.4]], "roof_triangles": [[0, 0, 0]], "wall_segments": []}

    assert privacy.generalise_records([record], built, 3, architecture.describe) == 1

    assert 6.0 <= record["height_m"] < 9.0 and record["height_m"] != 7.43
    assert record["roof_albedo"] in [list(colour) for colour in privacy.ROOF_ALBEDOS]
    assert record["roof_forms"] == [] and "planes" not in record["roof_survey"]
    style = record["architecture"]
    assert style["roof_shape"] == "gabled" and not style.get("measured_roof")
    assert style.get("roof_vertices") != [[0, 0, 7.4]] and "prior_height_m" not in record
    assert record["privacy"] == "generated"


def test_public_records_are_left_as_measured():
    record = {"id": "s", "height_m": 9.87, "roof_albedo": [0.3, 0.3, 0.3]}

    assert privacy.generalise_records([record], [footprint(SCHOOL, private_home=False)], 3, architecture.describe) == 0
    assert record == {"id": "s", "height_m": 9.87, "roof_albedo": [0.3, 0.3, 0.3]}
