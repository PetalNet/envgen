"""Private homes are built to look real, never as copies of the real ones.

A public or large building is matched to its real shape as closely as the data allows. Someone's house is not: it
stands where the real one stands and is about its size, and everything else is generated from the seed.

What a home keeps from the data, all of it coarse:
    where it is            the real position, moved by up to SHIFT_M
    how big it is          the real length and width, each rounded to STEP_M
    which way it faces     the real long axis, rounded to TURN_DEG and turned a little
    how tall it is         the band of BAND_M the measured height falls in; the height is drawn within the band
    what roof it has       the family only: pitched or flat

What it never keeps: the outline's corners, wings and additions; the measured roof planes, pitch, dormers and
chimneys; the roof's colour in the photo; any name, number or tag of the real building.
"""

from __future__ import annotations

import hashlib
import math

import numpy as np
from shapely import affinity
from shapely.geometry import Polygon, box

# Hand-set. Small enough that a street still reads correctly, large enough that no outline is the real one.
SHIFT_M = 1.2
STEP_M = 1.0
TURN_DEG = 5.0
JITTER_DEG = 3.0
BAND_M = 3.0
MIN_SIDE_M = 5.0
# A single-storey eave is about this high; no home is drawn lower.
MIN_HEIGHT_M = 2.7
# Linear reflectance of common roof coverings (asphalt shingle from dark to weathered, brown, slate grey).
# Illustrative, not observed: the real roof's colour is not used.
ROOF_ALBEDOS = ([0.06, 0.06, 0.065], [0.10, 0.10, 0.105], [0.16, 0.155, 0.15], [0.11, 0.085, 0.07], [0.13, 0.14, 0.15],
                [0.20, 0.19, 0.18])
PRIORS = [
    "privacy: a private home keeps its position within 1.2 m, its length and width to the metre and its long axis to "
    "5 degrees; its outline is a generated rectangle",
    "privacy: a private home's height is drawn within the 3 m band its measured height falls in",
    "privacy: a private home's roof keeps only its family (pitched or flat); planes, pitch and colour are generated",
]


def _random(seed: int, key: str) -> np.random.Generator:
    digest = hashlib.sha256(f"{seed}:{key}".encode()).digest()
    return np.random.default_rng(int.from_bytes(digest[:8], "little"))


def is_private(tags: dict, area_m2: float) -> bool:
    """A footprint's own flag wins; without one, a named home type is private and so is anything house-sized and unnamed."""
    if isinstance(tags.get("private_home"), bool):
        return tags["private_home"]
    kind = str(tags.get("class") or tags.get("building") or "")
    if kind in {"house", "detached", "residential", "semidetached_house", "terrace", "bungalow", "cabin",
                "static_caravan", "farm", "garage", "garages", "shed", "carport"}:
        return True
    from .resolve import HOUSE_MAX_M2

    public = kind not in {"", "yes", "building"} or any(tags.get(key) for key in ("amenity", "shop", "office", "leisure", "tourism"))
    return not public and area_m2 < HOUSE_MAX_M2


def generated_outline(real: Polygon, rng: np.random.Generator) -> Polygon:
    """A rectangle about where the real building is and about its size, with none of its corners."""
    rectangle = real.minimum_rotated_rectangle
    corners = np.asarray(rectangle.exterior.coords)[:4]
    edges = np.roll(corners, -1, axis=0) - corners
    lengths = np.linalg.norm(edges, axis=1)
    longest = int(np.argmax(lengths))
    # The bounding rectangle of an L or a T overstates the building; its sides are scaled to hold the real area.
    fill = math.sqrt(max(real.area, 1e-6) / max(rectangle.area, 1e-6))
    length = max(MIN_SIDE_M, round(float(lengths[longest]) * fill / STEP_M) * STEP_M)
    width = max(MIN_SIDE_M, round(float(lengths[(longest + 1) % 4]) * fill / STEP_M) * STEP_M)
    angle = math.degrees(math.atan2(edges[longest][1], edges[longest][0]))
    angle = round(angle / TURN_DEG) * TURN_DEG + rng.uniform(-JITTER_DEG, JITTER_DEG)
    centre = np.asarray(rectangle.centroid.coords[0]) + rng.uniform(-SHIFT_M, SHIFT_M, 2)
    outline = box(-length / 2, -width / 2, length / 2, width / 2)
    return affinity.translate(affinity.rotate(outline, angle, origin=(0, 0)), float(centre[0]), float(centre[1]))


def anonymise_footprints(footprints: list[dict], seed: int) -> tuple[list[dict], list[Polygon]]:
    """Replace each private home's outline with a generated one. Returns the footprints to build, and the real
    outlines of the homes, which are only for hiding the real roofs in the ground photo."""
    built, hidden = [], []
    for number, item in enumerate(footprints):
        polygon, tags = item["polygon"], item["tags"]
        if not is_private(tags, polygon.area):
            built.append(item)
            continue
        centroid = polygon.centroid
        # The key is coarse on purpose: it changes with the seed and the neighbourhood, not with the real outline.
        rng = _random(seed, f"home:{round(centroid.x / 4)}:{round(centroid.y / 4)}:{number}")
        outline = generated_outline(polygon, rng)
        hidden.append(polygon)
        small = polygon.area < 45
        built.append({
            "polygon": outline,
            "tags": {"dataset": "generated", "building": "shed" if small else "house", "private_home": True},
            "id": "home-" + hashlib.sha256(outline.wkb).hexdigest()[:16],
            "private": True,
            "outline_observation": {"status": "generated: private home, not the real outline"},
        })
    return built, hidden


def generalise_records(records: list[dict], footprints: list[dict], seed: int, describe) -> int:
    """Coarsen what was measured over each private home. `describe` rebuilds a record's style from its tags."""
    changed = 0
    for record, item in zip(records, footprints, strict=True):
        if not item.get("private"):
            continue
        changed += 1
        rng = _random(seed, f"roof:{record['id']}")
        measured = float(record["height_m"])
        low = max(MIN_HEIGHT_M, math.floor(measured / BAND_M) * BAND_M)
        record["height_m"] = float(rng.uniform(low, max(low + 0.3, math.floor(measured / BAND_M) * BAND_M + BAND_M)))
        record["height_from"] = f"generalised: drawn within the {BAND_M:g} m band of the measured height"
        record.pop("prior_height_m", None)
        style = record.get("architecture", {})
        survey = record.get("roof_survey", {})
        flat = (survey.get("roof_shape") or style.get("roof_shape")) == "flat" and survey.get("status") == "measured"
        tags = dict(item["tags"]) | {"roof:shape": "flat" if flat else "gabled"}
        record["roof_albedo"] = list(ROOF_ALBEDOS[int(rng.integers(len(ROOF_ALBEDOS)))])
        record["roof_forms"] = []
        record["roof_survey"] = {"status": "generalised", "reason": "private home: only the roof family is kept"}
        record["facade_reference"] = {"status": "prior", "reason": "private home: appearance is generated"}
        record["architecture"] = describe(record, tags)
        record["architecture"]["roof_shape_from"] = "generalised: roof family only; pitch and form are generated"
        record["privacy"] = "generated"
    return changed
