"""What stands on dry land: which plants, how many, where, and the stones between them.

LANDFIRE names the plant community of every 30 m of the country and how much of it is covered. Each dry community
has a list of its plants here, and each plant a liking: some keep to the banks of washes, some to rocky slopes, most
to the open flats. Tree-sized plants stand where the lidar saw a crown, at its height. Everything smaller is scattered
by the community's numbers, never read off a photo. Washes follow the drainage of the terrain.

The densities are priors: round numbers for a community in fair condition, scaled by the measured cover.
"""

from __future__ import annotations

import heapq
import math
from dataclasses import dataclass

import numpy as np
from scipy import ndimage
from scipy.spatial import cKDTree

from . import plants, rocks

VERSION = 1


@dataclass(frozen=True)
class Plant:
    per_ha: float
    # How many times as many stand on a wash's bank, and on a steep slope, as on the open flat.
    bank: float = 1.0
    slope: float = 1.0
    # Standing under a tree's crown suits it: a young saguaro needs a nurse.
    nursed: float = 1.0


# The shrub cover, in percent, at which a community's numbers hold.
REFERENCE_COVER = 24.0

CACTUS_SCRUB = {
    "saguaro": Plant(13, 0.5, 1.8), "saguaro_young": Plant(14, 0.8, 1.5, 6), "barrel": Plant(16, 0.8, 2.2, 1.5),
    "cholla": Plant(75, 0.6, 0.9), "prickly_pear": Plant(42, 1.6, 1.4, 2.5), "ocotillo": Plant(16, 0.4, 3.5),
    "creosote": Plant(330, 0.9, 0.35, 0.4), "bursage": Plant(1500, 0.9, 0.7, 1.8), "brittlebush": Plant(230, 1.2, 3.2),
    "dead_shrub": Plant(110, 1.8, 1.0, 1.2), "bunch_grass": Plant(420, 2.6, 1.3, 2.5),
}
COMMUNITIES: dict[str, dict] = {
    "cactus scrub": {
        "codes": (7109, 7090, 7091, 7073, 7108), "trees": {"palo_verde": 0.75, "mesquite": 0.25}, "bank_tree": "mesquite",
        "columnar": True, "plants": CACTUS_SCRUB, "stones": 1.0},
    "creosote flat": {
        "codes": (7087, 7074, 7082, 9310, 9150, 9147, 9153, 9146), "trees": {"mesquite": 0.6, "palo_verde": 0.4},
        "bank_tree": "mesquite", "columnar": False, "stones": 1.2,
        "plants": {"creosote": Plant(620, 1.3, 0.8), "bursage": Plant(1700, 1.1, 0.9), "cholla": Plant(22), "barrel": Plant(3, 1, 4),
                   "ocotillo": Plant(5, 0.6, 5), "yucca": Plant(6), "dead_shrub": Plant(110, 1.8), "bunch_grass": Plant(320, 3.0)}},
    "succulent and thorn scrub": {
        "codes": (7077, 7100, 7390, 7392, 7560, 7391, 7111, 9270, 9121), "trees": {"mesquite": 1.0}, "bank_tree": "mesquite",
        "columnar": False, "stones": 0.9,
        "plants": {"creosote": Plant(260), "prickly_pear": Plant(130, 1.2, 1.5, 2), "ocotillo": Plant(22, 0.4, 3), "yucca": Plant(60),
                   "saltbush": Plant(380), "bursage": Plant(600), "dead_shrub": Plant(120), "bunch_grass": Plant(1900, 1.8, 1.0, 1.5)}},
    "salt scrub": {
        "codes": (7081, 7088, 7075, 7066, 7153, 9008, 9009, 9010, 9151, 9023, 9032), "trees": {"mesquite": 1.0}, "bank_tree": "mesquite",
        "columnar": False, "stones": 0.5,
        "plants": {"saltbush": Plant(1500, 1.3), "bursage": Plant(800), "dead_shrub": Plant(200), "bunch_grass": Plant(500, 2)}},
    "dune scrub": {
        "codes": (7076, 9004, 9145, 7094), "trees": {"mesquite": 1.0}, "bank_tree": "mesquite", "columnar": False, "stones": 0.0,
        "plants": {"saltbush": Plant(420), "creosote": Plant(160), "yucca": Plant(40), "dead_shrub": Plant(120), "bunch_grass": Plant(1700)}},
    "desert grassland": {
        "codes": (7121, 7122, 7127, 7133, 7135, 7256, 7503, 7504, 9810), "trees": {"mesquite": 1.0}, "bank_tree": "mesquite",
        "columnar": False, "stones": 0.7,
        "plants": {"bunch_grass": Plant(9000, 1.3), "yucca": Plant(55), "bursage": Plant(400), "saltbush": Plant(160),
                   "prickly_pear": Plant(25, 1, 2), "dead_shrub": Plant(70)}},
    "sagebrush": {
        "codes": (7064, 7072, 7078, 7079, 7080, 7103, 7104, 7124, 7125, 7126, 9030, 7123), "trees": {"juniper": 1.0},
        "bank_tree": "juniper", "columnar": False, "stones": 0.6,
        "plants": {"sagebrush": Plant(3600, 1.4, 0.8), "saltbush": Plant(350), "dead_shrub": Plant(260), "bunch_grass": Plant(6500, 1.4)}},
    "pinyon and juniper": {
        "codes": (7016, 7017, 7019, 7025, 7049, 7059, 7102, 7115, 7116, 7119, 7101), "trees": {"juniper": 1.0}, "bank_tree": "juniper",
        "columnar": False, "stones": 1.1,
        "plants": {"sagebrush": Plant(900, 1.4), "saltbush": Plant(150), "prickly_pear": Plant(30, 0.6, 2), "yucca": Plant(35),
                   "dead_shrub": Plant(200), "bunch_grass": Plant(3200, 1.5)}},
    "desert riverside": {
        "codes": (9034, 9035, 9148, 9152, 9154, 9533, 9534, 9535, 9652, 9654), "trees": {"mesquite": 1.0}, "bank_tree": "mesquite",
        "columnar": False, "stones": 0.6,
        "plants": {"creosote": Plant(200), "saltbush": Plant(700), "bursage": Plant(500), "dead_shrub": Plant(260), "bunch_grass": Plant(1800)}},
}
NAMES = list(COMMUNITIES)
CODES = {code: name for name, community in COMMUNITIES.items() for code in community["codes"]}
# Towns, roads and farms interrupt a community without ending it: such cells take the nearest dry one if the tile is dry.
DRY_SHARE = 0.5

# Drainage: ground that this much land drains through is a wash; its bed's half width grows with it. Priors.
WASH_FROM_M2 = 9000.0
WASH_CELL_M = 4.0
BANK_M = 7.0
# Beyond the tile only what shows from afar is drawn: everything shrub-sized this far past the edge, then fewer.
FULL_BEYOND_M = 220.0
FAR_KINDS = ("saguaro", "palo_verde", "mesquite", "juniper", "ocotillo", "creosote", "sagebrush", "saltbush")
FAR_SHARE = 0.4
# Tree-sized plants per hectare where no lidar crown says. A prior, replaced by the tile's own count when it has one.
TREES_PER_HA = 45.0
# Loose stones lie in groups, each a small mesh of its own; boulders stand singly, most on steep ground.
STONE_GROUPS_PER_HA = 520.0
BOULDERS_PER_HA = 9.0
STEEP = (0.12, 0.40)  # rise over run, from gentle to steep

BIG = ("saguaro", "palo_verde", "mesquite", "juniper", "ocotillo", "saguaro_young", "yucca")
COLUMNS = ("x_cm", "y_cm", "z_cm", "yaw_deg", "pitch_deg", "roll_deg", "scale_xy", "scale_z")
STONE_GROUPS, BOULDERS = len(rocks.GROUPS), len(rocks.BOULDERS)


def community_grid(codes: np.ndarray) -> tuple[np.ndarray, float]:
    """The index in NAMES of each cell's community, -1 where the land is not dry, and the dry share."""
    index = np.full(codes.shape, -1, np.int16)
    for code in np.unique(codes):
        if int(code) in CODES:
            index[codes == code] = NAMES.index(CODES[int(code)])
    share = float((index >= 0).mean())
    if share >= DRY_SHARE and share < 1:
        # LANDFIRE gives water its own code; nothing dry grows there.
        nearest = ndimage.distance_transform_edt(index < 0, return_distances=False, return_indices=True)
        index = np.where(codes == 7292, -1, index[tuple(nearest)])
    return index, share


def drainage(height: np.ndarray, cell_m: float) -> np.ndarray:
    """How much land drains through each cell, in square metres. Hollows fill and spill (a priority flood)."""
    rows, columns = height.shape
    flat = height.ravel().tolist()
    done = np.zeros(height.size, bool)
    receiver = np.full(height.size, -1, np.int64)
    edge = np.zeros(height.shape, bool)
    edge[[0, -1]], edge[:, [0, -1]] = True, True
    heap = [(flat[i], i) for i in np.flatnonzero(edge.ravel()).tolist()]
    done[[i for _, i in heap]] = True
    heapq.heapify(heap)
    order = []
    steps = [(-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1)]
    closed = done.tolist()
    while heap:
        level, cell = heapq.heappop(heap)
        order.append(cell)
        row, column = divmod(cell, columns)
        for down, across in steps:
            r, c = row + down, column + across
            if 0 <= r < rows and 0 <= c < columns:
                other = r * columns + c
                if not closed[other]:
                    closed[other] = True
                    receiver[other] = cell
                    heapq.heappush(heap, (max(flat[other], level + 1e-5), other))
    area = [cell_m**2] * height.size
    into = receiver.tolist()
    for cell in reversed(order):
        if into[cell] >= 0:
            area[into[cell]] += area[cell]
    return np.array(area).reshape(rows, columns)


def washes(area: np.ndarray, cell_m: float) -> tuple[np.ndarray, np.ndarray]:
    """How far inside a wash's bed each cell is (0 to 1), and how near its bank (0 to 1)."""
    channel = area >= WASH_FROM_M2
    if not channel.any():
        return np.zeros(area.shape, np.float32), np.zeros(area.shape, np.float32)
    distance, where = ndimage.distance_transform_edt(~channel, return_indices=True)
    half = 0.7 + 0.30 * (area[tuple(where)] / 1000.0) ** 0.42
    inside = ndimage.gaussian_filter(half, 1.5) - distance * cell_m
    bed = np.clip(inside / 1.2 + 0.5, 0, 1)
    return bed.astype(np.float32), (np.clip(1 + inside / BANK_M, 0, 1) * (1 - bed)).astype(np.float32)


@dataclass
class Ground:
    """What the scatter needs to know of a square of land, on one north-up grid centred on the tile."""

    cell_m: float
    size_m: float
    height: np.ndarray  # metres above the origin
    slope: np.ndarray
    bed: np.ndarray
    bank: np.ndarray
    community: np.ndarray
    cover: np.ndarray  # shrub cover over the reference
    clear: np.ndarray  # where nothing may stand: paving, buildings

    def at(self, values: np.ndarray, east: np.ndarray, north: np.ndarray) -> np.ndarray:
        row = np.clip(((self.size_m / 2 - north) / self.cell_m).astype(int), 0, values.shape[0] - 1)
        column = np.clip(((east + self.size_m / 2) / self.cell_m).astype(int), 0, values.shape[1] - 1)
        return values[row, column]


def _tree_kind(community: dict, height: float, radius: float, near_bank: float, rng: np.random.Generator) -> str:
    # A crown over four times as tall as it is wide is no tree here but a column with arms.
    if community["columnar"] and height > 2.8 and height / max(radius, 0.1) > 3.4:
        return "saguaro"
    if rng.random() < near_bank * 0.7:
        return community["bank_tree"]
    kinds = list(community["trees"])
    return kinds[rng.choice(len(kinds), p=list(community["trees"].values()))]


def trees_from_crowns(records: list[dict], ground: Ground, rng: np.random.Generator) -> tuple[list[tuple], list[dict]]:
    """The tree-sized plants the lidar saw on dry land, as (kind, east, north, height, radius), and the trees elsewhere."""
    dry, rest = [], []
    for tree in records:
        east, north = np.array([tree["east_m"]]), np.array([tree["north_m"]])
        index = int(ground.at(ground.community, east, north)[0])
        if index < 0:
            rest.append(tree)
            continue
        kind = _tree_kind(COMMUNITIES[NAMES[index]], tree["height_m"], tree["crown_radius_m"], float(ground.at(ground.bank, east, north)[0]), rng)
        dry.append((kind, tree["east_m"], tree["north_m"], tree["height_m"], tree["crown_radius_m"]))
    return dry, rest


def scatter(ground: Ground, tile_m: float, crowns: list[tuple], seed: int) -> dict[str, np.ndarray]:
    """Every plant by kind: columns east, north, wanted height (m), wanted radius (m; 0 where the mesh's own serves).

    Large plants are placed first; a smaller one gives way where it would stand inside a larger.
    """
    rng = np.random.default_rng([seed, 88007])
    half, edge = ground.size_m / 2, tile_m / 2
    crowded: list[np.ndarray] = []  # east, north, radius of what already stands
    placed: dict[str, list[np.ndarray]] = {}

    def put(kind: str, rows: np.ndarray, reach: float) -> None:
        if len(rows):
            placed.setdefault(kind, []).append(rows)
            radius = np.where(rows[:, 3] > 0, rows[:, 3], reach)
            crowded.append(np.column_stack([rows[:, :2], radius]))

    for kind in sorted({crown[0] for crown in crowns}):
        rows = np.array([crown[1:] for crown in crowns if crown[0] == kind], float)
        if kind == "saguaro":
            rows[:, 3] = 0
        put(kind, rows, 0.5)
    own = len(crowns) / (tile_m**2 / 1e4)
    trees_per_ha = own if len(crowns) >= 20 else TREES_PER_HA

    present = [index for index in np.unique(ground.community) if index >= 0]
    kinds = [kind for kind in plants.VARIANTS if any(kind in COMMUNITIES[NAMES[index]]["plants"] or kind in COMMUNITIES[NAMES[index]]["trees"]
                                                     for index in present)]
    reach = {kind: float(np.mean([mesh.radius_cm for mesh in _meshes(kind, seed)])) / 100 for kind in kinds}
    steep = np.clip((ground.slope - STEEP[0]) / (STEEP[1] - STEEP[0]), 0, 1)
    # Plants come in companies: more here, fewer there, over tens of metres, and never evenly.
    drift = np.exp(0.55 * _field(rng, ground, 9.0) + 0.35 * _field(rng, ground, 45.0) - 0.2)
    for kind in sorted(kinds, key=lambda name: -reach[name]):
        amount = np.zeros(ground.community.shape, np.float32)
        for index in present:
            community = COMMUNITIES[NAMES[index]]
            here = ground.community == index
            if kind in community["trees"]:
                share = community["trees"][kind]
                likes = Plant(trees_per_ha * share, 2.6 if kind == community["bank_tree"] else 1.2, 0.8)
            elif kind in community["plants"]:
                likes = community["plants"][kind]
            else:
                continue
            liking = (1 + (likes.bank - 1) * ground.bank) * (1 + (likes.slope - 1) * steep)
            amount += here * likes.per_ha * liking
        amount *= drift * np.where(ground.bed > 0.3, 0.02, 1) * ~ground.clear
        if kind not in ("palo_verde", "mesquite", "juniper"):
            amount *= ground.cover
        east_of = (np.arange(amount.shape[1]) + 0.5) * ground.cell_m - half
        north_of = half - (np.arange(amount.shape[0]) + 0.5) * ground.cell_m
        beyond = np.maximum(np.maximum(np.abs(east_of)[None], np.abs(north_of)[:, None]) - edge, 0)
        if kind in ("palo_verde", "mesquite", "juniper") and len(crowns) >= 20:
            amount[beyond <= 0] = 0  # the tile's own trees are measured
        far = np.where(beyond <= FULL_BEYOND_M, 1.0, FAR_SHARE if kind in FAR_KINDS else 0.0)
        # Low plants stop being drawn at all sooner than shrubs do, and thin out to it.
        if kind not in FAR_KINDS:
            far = np.clip(1 - beyond / FULL_BEYOND_M, 0, 1)
        if kind in ("saguaro", "palo_verde", "mesquite", "juniper"):
            far = np.ones_like(far)
        expected = amount * far * ground.cell_m**2 / 1e4
        nursed = max(COMMUNITIES[NAMES[index]]["plants"].get(kind, Plant(0)).nursed for index in present)
        count = rng.poisson(expected * max(nursed, 1.0))
        rows, columns = np.nonzero(count)
        times = count[rows, columns]
        rows, columns = np.repeat(rows, times), np.repeat(columns, times)
        east = east_of[columns] + rng.uniform(-0.5, 0.5, len(rows)) * ground.cell_m
        north = north_of[rows] + rng.uniform(-0.5, 0.5, len(rows)) * ground.cell_m
        keep = np.ones(len(rows), bool)
        if crowded and len(rows):
            standing = np.concatenate(crowded)
            # Under a crown is a fine place for a small plant; inside a trunk is not.
            canopy = standing[:, 2] > 1.2
            for group, room in ((standing[canopy], None), (standing[~canopy], 0.75)):
                if not len(group):
                    continue
                distance, nearest = cKDTree(group[:, :2]).query(np.column_stack([east, north]), distance_upper_bound=8.0)
                near = np.isfinite(distance)
                theirs = group[np.where(near, nearest, 0), 2]
                if room is None:
                    under = near & (distance < theirs)
                    if kind in BIG and kind != "saguaro_young":
                        keep &= ~under
                    else:
                        keep &= ~(near & (distance < 0.35 + 0.4 * reach[kind]))
                        if nursed > 1:
                            keep &= under | (rng.random(len(rows)) < 1 / nursed)
                    continue
                keep &= ~(near & (distance < room * (theirs + reach[kind])))
        elif nursed > 1:
            keep &= rng.random(len(rows)) < 1 / nursed
        east, north = east[keep], north[keep]
        if len(east) > 1:
            pairs = cKDTree(np.column_stack([east, north])).query_pairs(1.1 * reach[kind], output_type="ndarray")
            lost = np.zeros(len(east), bool)
            lost[pairs[:, 1]] = True
            east, north = east[~lost], north[~lost]
        size = np.zeros(len(east))
        if kind in ("palo_verde", "mesquite", "juniper"):
            size = np.clip(rng.lognormal(math.log(3.6), 0.28, len(east)), 2.0, 8.0)
        elif kind == "saguaro":
            size = np.clip(rng.normal(5.6, 2.0, len(east)), 2.8, 10.5)
        radius = 0.62 * size if kind in ("palo_verde", "mesquite") else 0.42 * size if kind == "juniper" else np.zeros(len(east))
        put(kind, np.column_stack([east, north, size, radius]), reach[kind])
    return {kind: np.concatenate(rows) for kind, rows in placed.items()}


_CACHE: dict[tuple[str, int], list[plants.Mesh]] = {}


def _meshes(kind: str, seed: int) -> list[plants.Mesh]:
    if (kind, seed) not in _CACHE:
        _CACHE[kind, seed] = [plants.build(kind, variant, seed) for variant in range(len(plants.VARIANTS[kind]))]
    return _CACHE[kind, seed]


def _field(rng: np.random.Generator, ground: Ground, size_m: float) -> np.ndarray:
    field = ndimage.gaussian_filter(rng.standard_normal(ground.height.shape).astype(np.float32), max(size_m / ground.cell_m, 0.5))
    return field / max(float(field.std()), 1e-6)


def height_at(height: np.ndarray, spacing_m: float, size_m: float, east: np.ndarray, north: np.ndarray) -> np.ndarray:
    """Between the four vertices around each point, on a north-up grid of vertices whose edge is the square's edge."""
    return ndimage.map_coordinates(height, [(size_m / 2 - north) / spacing_m, (east + size_m / 2) / spacing_m], order=1, mode="nearest")


def instances(kind: str, rows: np.ndarray, seed: int, surface) -> list[np.ndarray]:
    """The instances of each variant of a plant: COLUMNS each. `surface(east, north)` gives metres above the origin."""
    meshes = _meshes(kind, seed)
    rng = np.random.default_rng([seed, 5501, list(plants.VARIANTS).index(kind)])
    heights = np.array([mesh.height_cm for mesh in meshes]) / 100
    radii = np.array([mesh.radius_cm for mesh in meshes]) / 100
    count = len(rows)
    wanted, wide = rows[:, 2], rows[:, 3]
    # A plant of a wanted height takes the variant built nearest that size, or now and then its neighbour.
    gap = np.abs(np.log(np.maximum(wanted, 0.1)[:, None] / heights[None])) + rng.uniform(0, 0.22, (count, len(meshes)))
    variant = np.where(wanted > 0, gap.argmin(axis=1), rng.integers(0, len(meshes), count))
    own = np.clip(rng.lognormal(0, 0.17, count), 0.62, 1.45)
    tall = np.where(wanted > 0, wanted / heights[variant], own)
    broad = np.where(wide > 0, wide / radii[variant], np.where(wanted > 0, np.clip(tall, 0.8, 1.25), own * rng.uniform(0.9, 1.1, count)))
    # Past half again its built proportions a tree looks stretched, whatever the lidar made of its crown.
    broad = np.clip(broad, tall * 0.62, tall * 1.5)
    lean = {"saguaro": 0.7, "saguaro_young": 1.5}.get(kind, 3.0)
    east, north = rows[:, 0], rows[:, 1]
    out = np.column_stack([north * 100, east * 100, surface(east, north) * 100 - 1.5, rng.uniform(0, 360, count),
                           rng.normal(0, lean, count), rng.normal(0, lean, count), broad, tall])
    return [out[variant == index] for index in range(len(meshes))]


def stones(ground: Ground, tile_m: float, seed: int, surface, slopes) -> dict[str, np.ndarray]:
    """Groups of loose stones and single boulders, as instances by mesh name. They lie with the slope they lie on."""
    rng = np.random.default_rng([seed, 40127])
    half, edge = ground.size_m / 2, tile_m / 2
    lying = np.zeros(ground.community.shape, np.float32)
    for index in np.unique(ground.community):
        if index >= 0:
            lying[ground.community == index] = COMMUNITIES[NAMES[index]]["stones"]
    steep = np.clip((ground.slope - STEEP[0]) / (STEEP[1] - STEEP[0]), 0, 1)
    drift = np.exp(0.8 * _field(rng, ground, 6.0) + 0.5 * _field(rng, ground, 30.0) - 0.4)
    # Outcrop country: boulders keep each other's company.
    outcrop = np.exp(1.5 * _field(rng, ground, 14.0) - 1.1)
    east_of = (np.arange(lying.shape[1]) + 0.5) * ground.cell_m - half
    north_of = half - (np.arange(lying.shape[0]) + 0.5) * ground.cell_m
    beyond = np.maximum(np.maximum(np.abs(east_of)[None], np.abs(north_of)[:, None]) - edge, 0)
    out: dict[str, np.ndarray] = {}
    for name, number, per_ha in (("stones", STONE_GROUPS, STONE_GROUPS_PER_HA * drift * (1 + 1.2 * steep + 0.8 * ground.bank)),
                                 ("boulder", BOULDERS, BOULDERS_PER_HA * outcrop * (0.35 + 7 * steep + 1.0 * ground.bank))):
        amount = lying * per_ha * ~ground.clear * np.where(ground.bed > 0.3, 0.15, 1)
        amount *= np.clip(1 - beyond / 60.0, 0, 1) if name == "stones" else np.where(beyond < 900, 1, 0.3)
        # Loose stones roll off a cliff; what stands there is the rock itself.
        amount = amount * (ground.slope < 0.9)
        count = rng.poisson(amount * ground.cell_m**2 / 1e4)
        rows, columns = np.nonzero(count)
        times = count[rows, columns]
        rows, columns = np.repeat(rows, times), np.repeat(columns, times)
        east = east_of[columns] + rng.uniform(-0.5, 0.5, len(rows)) * ground.cell_m
        north = north_of[rows] + rng.uniform(-0.5, 0.5, len(rows)) * ground.cell_m
        number_of = rng.integers(0, number, len(rows))
        to_north, to_east = slopes(east, north)
        if name == "stones":
            # A group is laid flat on the ground it lies on, so it keeps to turns that need no roll of its own.
            scale, yaw = rng.uniform(0.75, 1.3, len(rows)), np.zeros(len(rows))
            pitch, roll, sink = np.degrees(np.arctan(to_north)), -np.degrees(np.arctan(to_east)), 0.8
        else:
            scale, yaw = np.clip(rng.lognormal(-0.75, 0.45, len(rows)), 0.18, 1.3), rng.uniform(0, 360, len(rows))
            pitch, roll = rng.normal(0, 9, len(rows)), rng.normal(0, 9, len(rows))
            # A boulder is bedded to near its broadest, and on a slope its downhill side is bedded too.
            sink = (30 + 55 * np.hypot(to_north, to_east)) * scale
        table = np.column_stack([north * 100, east * 100, surface(east, north) * 100 - sink, yaw, pitch, roll, scale, scale])
        for index in range(number):
            out[f"{name}_{index}"] = table[number_of == index]
    return out


# LANDFIRE's cover codes: the percent covered is the code less this, by lifeform.
COVER_BASE = ((110, 199, 100), (210, 279, 200), (310, 399, 300))


def cover_factor(codes: np.ndarray) -> np.ndarray:
    """Vegetation cover beside the reference; where the code is not one of living cover, the middle of the rest."""
    percent = np.full(codes.shape, np.nan, np.float32)
    for low, high, base in COVER_BASE:
        here = (codes >= low) & (codes <= high)
        percent[here] = codes[here] - base
    percent[codes == 100] = 6  # sparse vegetation
    known = np.isfinite(percent)
    percent[~known] = float(np.median(percent[known])) if known.any() else REFERENCE_COVER
    return np.clip(ndimage.gaussian_filter(percent, 1.5, mode="nearest") / REFERENCE_COVER, 0.35, 1.9).astype(np.float32)


def _surface(block: dict, out) -> np.ndarray:
    """A heightmap as the engine reads it: north-up vertices, metres above the origin."""
    from PIL import Image

    stored = np.asarray(Image.open(out / block["heightmap"])).astype(np.float64)
    metres = (block["location_cm"][2] + (stored - 32768.0) * block["scale"][2] / 128.0) / 100
    return np.swapaxes(metres, 0, 1)[::-1]


def survey(codes: np.ndarray, cover: np.ndarray, code_cell_m: float, tile_height: np.ndarray, quad_m: float,
           around: np.ndarray | None, around_cell_m: float, clear: np.ndarray, cell_m: float = 2.0) -> tuple[Ground, float, object, object]:
    """The land on one grid: heights, slopes, washes and communities, over the surround where there is one.

    `codes` and `cover` are north-up rasters centred on the tile; `clear` covers the tile alone.
    """
    tile_m = (tile_height.shape[0] - 1) * quad_m
    size = (around.shape[0] - 1) * around_cell_m if around is not None else tile_m

    def surface(east: np.ndarray, north: np.ndarray) -> np.ndarray:
        own = height_at(tile_height, quad_m, tile_m, east, north)
        if around is None:
            return own
        inside = np.maximum(np.abs(east), np.abs(north)) <= tile_m / 2
        return np.where(inside, own, height_at(around, around_cell_m, size, east, north))

    def slopes(east: np.ndarray, north: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
        return ((surface(east, north + 0.6) - surface(east, north - 0.6)) / 1.2,
                (surface(east + 0.6, north) - surface(east - 0.6, north)) / 1.2)

    def lattice(cell: float, reach: float) -> tuple[np.ndarray, np.ndarray]:
        steps = np.arange(round(reach / cell)) * cell + cell / 2 - reach / 2
        return np.meshgrid(steps, -steps)

    east, north = lattice(cell_m, size)
    height = surface(east, north)
    broad = ndimage.gaussian_filter(height, 6.0 / cell_m, mode="nearest")
    slope = np.hypot(*np.gradient(broad, cell_m)).astype(np.float32)
    # Water comes from past the tile's edge: drainage is worked out over some of the surround too.
    reach = min(size, tile_m + 1600.0)
    far_east, far_north = lattice(WASH_CELL_M, reach)
    area = drainage(ndimage.gaussian_filter(surface(far_east, far_north), 0.7), WASH_CELL_M)
    bed, bank = washes(area, WASH_CELL_M)

    def spread(values: np.ndarray, own_cell: float, own_size: float, order: int, outside: float) -> np.ndarray:
        rows, columns = (own_size / 2 - north) / own_cell - 0.5, (east + own_size / 2) / own_cell - 0.5
        found = ndimage.map_coordinates(values, [rows, columns], order=order, mode="nearest")
        return np.where(np.maximum(np.abs(east), np.abs(north)) <= own_size / 2, found, outside)

    index, share = community_grid(codes)
    ground = Ground(
        cell_m, size, height, slope,
        spread(bed, WASH_CELL_M, reach, 1, 0).astype(np.float32), spread(bank, WASH_CELL_M, reach, 1, 0).astype(np.float32),
        spread(index, code_cell_m, codes.shape[0] * code_cell_m, 0, -1).astype(np.int16),
        spread(cover_factor(cover), code_cell_m, codes.shape[0] * code_cell_m, 1, 1).astype(np.float32),
        spread(clear.astype(np.float32), tile_m / clear.shape[0], tile_m, 0, 0) > 0.5,
    )
    return ground, share, surface, slopes


def tile_share(codes: np.ndarray, code_cell_m: float, tile_m: float) -> float:
    """How much of the tile's land a dry community covers, leaving out what people built on."""
    middle, half = codes.shape[0] / 2, tile_m / 2 / code_cell_m
    own = codes[int(middle - half):int(math.ceil(middle + half)), int(middle - half):int(math.ceil(middle + half))]
    natural = ~(((own >= 7295) & (own <= 7300)) | (own == 7292))
    return float(np.isin(own, list(CODES))[natural].mean()) if natural.any() else 0.0


def write(out, ground: Ground, tile_m: float, records: list[dict], surface, slopes, seed: int) -> dict:
    """Place everything and write it: a mesh file per plant variant, one table of instances, the washes for the ground."""
    crowns, rest = trees_from_crowns(records, ground, np.random.default_rng([seed, 311]))
    standing = scatter(ground, tile_m, crowns, seed)
    folder = out / "plants"
    folder.mkdir(exist_ok=True)
    for old in folder.glob("*.egm"):
        old.unlink()
    meshes, tables, first = [], [], 0
    for kind, rows in standing.items():
        for variant, table in enumerate(instances(kind, rows, seed, surface)):
            if not len(table):
                continue
            mesh = _meshes(kind, seed)[variant]
            name = f"{kind}_{variant}"
            mesh.write(folder / f"{name}.egm")
            tree = kind in BIG and kind not in ("saguaro_young", "yucca")
            meshes.append({"name": name, "kind": kind, "file": f"plants/{name}.egm", "first": first, "count": len(table),
                           "height_cm": round(mesh.height_cm, 1), "radius_cm": round(mesh.radius_cm, 1),
                           "stencil": "tree" if tree else "grass", "trunk_radius_cm": TRUNKS.get(kind, 0)})
            tables.append(table)
            first += len(table)
    for name, table in stones(ground, tile_m, seed, surface, slopes).items():
        if len(table):
            meshes.append({"name": name, "kind": "rock", "scan": name, "first": first, "count": len(table),
                           "stencil": "ground", "trunk_radius_cm": 0})
            tables.append(table)
            first += len(table)
    (np.concatenate(tables) if tables else np.zeros((0, len(COLUMNS)))).astype("<f4").tofile(out / "dryland.bin")
    # The bed shows in the ground itself: pale loose sand, with nothing lying on it.
    from PIL import Image

    from . import frame

    pixels = round(tile_m)
    steps = np.arange(pixels) + 0.5 - tile_m / 2
    east, north = np.meshgrid(steps, -steps)
    rows, columns = (ground.size_m / 2 - north) / ground.cell_m - 0.5, (east + ground.size_m / 2) / ground.cell_m - 0.5
    bed = ndimage.map_coordinates(ground.bed, [rows, columns], order=1, mode="nearest")
    Image.fromarray(frame.to_unreal_layout(np.rint(np.clip(bed, 0, 1) * 255).astype(np.uint8))).save(out / "washes.png")
    here = np.maximum(np.abs(steps)[None], np.abs(steps)[:, None])
    found = {NAMES[index]: round(float((ground.community == index).mean()), 3) for index in np.unique(ground.community) if index >= 0}
    return {
        "file": "dryland.bin", "files": ["dryland.bin", "washes.png", *[mesh["file"] for mesh in meshes if "file" in mesh]],
        "washes": "washes.png", "columns": list(COLUMNS), "count": first, "meshes": meshes, "communities": found,
        "wash_share": float((bed[here <= tile_m / 2] > 0.5).mean()), "crowns": len(crowns), "trees_elsewhere": rest,
        "priors": [
            "prior: plants per hectare of each community, scaled by LANDFIRE's cover; not a count of the plants there",
            "prior: a lidar crown on dry land is a tree of that community; one over 3.4 times as tall as its radius, a saguaro",
            "prior: washes are where the terrain drains 0.9 ha or more; bed widths follow the drained area",
        ],
    }


# What a walker or a drone runs into, in centimetres of radius at the mesh's own size.
TRUNKS = {"saguaro": 24, "saguaro_young": 13, "palo_verde": 14, "mesquite": 16, "juniper": 16, "barrel": 20, "yucca": 8}
