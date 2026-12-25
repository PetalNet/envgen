import numpy as np

from envgen import turf


def _full_but_for_bare_spots(packed, inside):
    """Turf at full density everywhere in `inside` but a few spots worn to earth, which carry height zero."""
    bare = packed[2] == 0
    assert np.all(packed[0][inside & ~bare] == 1) and np.all(packed[0][inside & bare] == 0)
    assert bare[inside].mean() < 0.05


def test_tuft_footprints_stay_inside_grass_at_a_diagonal_paved_edge():
    rows, columns = np.indices((64, 64))
    grass = (columns > rows).astype(np.float32)
    flat = np.zeros(grass.shape)
    packed, _ = turf.growth(grass, np.zeros((3, *grass.shape)), flat, flat, 0.5, 7)

    # Tufts stand only between the centres of supported cells, so a centre's distance to the nearest paved cell's
    # edge is the least a tuft can have: more than the widest tuft's radius, yet no bare rim is left.
    from scipy.ndimage import distance_transform_edt

    to_paving_m = (distance_transform_edt(grass > 0.5) - 0.5) * 0.5
    widest_m = max(v["radius_cm"] for v in turf.describe()["varieties"]) / 100
    supported = packed[0] > 0
    assert to_paving_m[supported].min() > widest_m
    _full_but_for_bare_spots(packed, columns > rows + 1)
    assert packed[:2, columns <= rows].max() == 0


def test_photo_wear_shortens_continuous_grass_without_growing_on_paving():
    grass = np.ones((96, 96), dtype=np.float32)
    grass[:, :12] = 0
    ratio = np.zeros((3, 96, 96), dtype=np.float32)
    ratio[1, :, 48:] = 0.15
    flat = np.zeros(grass.shape)
    packed, report = turf.growth(grass, ratio, flat, flat, 0.5, 7)

    assert packed[:2, :, :12].max() == 0
    _full_but_for_bare_spots(packed, np.indices(grass.shape)[1] >= 12)
    assert packed[2, 12:-12, 20:40].mean() < packed[2, 12:-12, 60:80].mean()
    assert np.array_equal(packed, turf.growth(grass, ratio, flat, flat, 0.5, 7)[0])
    assert report["priors"] and np.isfinite(packed).all()


def test_edges_and_canopy_carry_taller_grass_but_flat_colour_still_has_clumps():
    grass = np.ones((96, 96), dtype=np.float32)
    grass[:, :12] = 0
    flat = np.zeros(grass.shape)
    canopy = flat.copy()
    canopy[40:60, 40:60] = 8
    packed, _ = turf.growth(grass, np.zeros((3, 96, 96)), canopy, flat, 0.5, 7)

    assert packed[1, :, 13:15].mean() > packed[1, 10:30, 30:50].mean() * 2
    assert packed[1, 44:56, 44:56].mean() > packed[1, 10:30, 30:50].mean() * 2
    assert packed[2, 44:56, 44:56].mean() > packed[2, 10:30, 30:50].mean()
    assert packed[2, 10:30, 30:50].std() > 0.005


def test_no_grass_or_no_paving_stays_finite_without_inventing_an_edge():
    flat = np.zeros((32, 32))
    for grass in (flat, flat + 1):
        packed, _ = turf.growth(grass, np.zeros((3, 32, 32)), flat, flat, 1, 0)
        assert np.isfinite(packed).all() and packed.min() >= 0 and packed.max() <= 1
    assert turf.growth(flat, np.zeros((3, 32, 32)), flat, flat, 1, 0)[0][:2].max() == 0


def test_path_majority_cells_do_not_place_tufts_but_grass_keeps_full_density():
    grass = np.ones((32, 32), dtype=np.float32)
    grass[:, :8] = 0
    grass[:, 8:10] = 0.25
    grass[:, 10:12] = 0.49
    grass[:, 12:16] = 0.51
    flat = np.zeros(grass.shape)
    packed, _ = turf.growth(grass, np.zeros((3, 32, 32)), flat, flat, 0.5, 7)

    assert packed[:2, :, :12].max() == 0
    _full_but_for_bare_spots(packed, np.indices(grass.shape)[1] >= 12)


def test_paving_far_from_the_grass_edge_does_not_receive_the_fringe_height_boost():
    grass = np.ones((24, 24), dtype=np.float32)
    grass[:, 12:] = 0.2
    flat = np.zeros(grass.shape)
    packed, _ = turf.growth(grass, np.zeros((3, *grass.shape)), flat, flat, 1, 7)

    _full_but_for_bare_spots(packed, np.indices(grass.shape)[1] < 12)
    assert packed[:2, :, 12:].max() == 0
    assert packed[2, :, -3:].mean() < packed[2, :, 11:13].mean()


def test_appearance_distinguishes_wear_from_edges_without_changing_placement():
    grass = np.ones((96, 96), dtype=np.float32)
    grass[:, :12] = 0
    ratio = np.zeros((3, 96, 96), dtype=np.float32)
    ratio[1, :, 48:] = 0.15
    flat = np.zeros(grass.shape)
    before, _ = turf.growth(grass, ratio, flat, flat, 0.5, 7)
    appearance = turf.condition(grass, ratio, 0.5).physical

    assert appearance[:, :, :12].max() == 0
    assert appearance[0, 12:-12, 20:40].mean() > appearance[0, 12:-12, 60:80].mean()
    assert appearance[1, :, 12:14].mean() > 0.5
    assert appearance[1, :, 20:].max() == 0
    assert np.array_equal(before, turf.growth(grass, ratio, flat, flat, 0.5, 7)[0])


def test_uniform_or_empty_photo_does_not_invent_wear_or_an_edge():
    flat = np.zeros((24, 24))
    for grass in (flat, flat + 1):
        assert not turf.condition(grass, np.zeros((3, *grass.shape)), 0.5).physical.any()


def test_condition_continuations_use_original_nearest_grass_and_preserve_valid_zeros():
    from scipy import ndimage

    grass = np.zeros((7, 9), dtype=np.float32)
    grass[1:3, 1:3] = 1
    grass[4:6, 6:8] = 1
    grass[3, 4] = 0.5
    ratio = np.zeros((3, *grass.shape), dtype=np.float32)
    ratio[1] = np.arange(grass.size).reshape(grass.shape)
    controls = turf.condition(grass, ratio, 0.5)
    inside = grass > 0.5
    signal = ndimage.gaussian_filter(ratio[1] - ratio[0], turf.GROWTH_SETTINGS["patch_m"] / 0.5)
    low, high = np.percentile(signal[inside], [5, 95])
    wear = 1 - np.clip((signal - low) / (high - low), 0, 1)
    edge = np.clip(1 - ndimage.distance_transform_edt(inside) * 0.5 / turf.GROWTH_SETTINGS["fringe_m"], 0, 1)
    original = np.stack([wear * inside, edge * inside, np.zeros(grass.shape)]).astype(np.float32)
    nearest = ndimage.distance_transform_edt(~inside, return_distances=False, return_indices=True)
    assert np.array_equal(controls.physical, original)
    assert np.array_equal(controls.colour, original[:, nearest[0], nearest[1]])
    assert np.array_equal(controls.near_response, original[:, nearest[0], nearest[1]])
    assert np.array_equal(controls.near_response[:, inside], original[:, inside])
    assert inside[nearest[0], nearest[1]].all()
    donors = np.argwhere(inside)
    for row, column in np.argwhere(~inside):
        distances = ((donors - [row, column]) ** 2).sum(axis=1)
        chosen = nearest[:, row, column]
        assert ((chosen - [row, column]) ** 2).sum() == distances.min()
    assert np.any(inside & (original[0] == 0))
    assert np.any((~inside) & (controls.colour[0] == 0))
    assert np.any((~inside) & (controls.near_response[0] == 0))
    assert not controls.near_response[2].any()


def test_condition_continuations_empty_and_full_grass_match_physical():
    for value in (0, 1):
        grass = np.full((5, 7), value, dtype=np.float32)
        controls = turf.condition(grass, np.zeros((3, *grass.shape)), 0.5)
        assert np.array_equal(controls.colour, controls.physical)
        assert np.array_equal(controls.near_response, controls.physical)
        assert not controls.colour.any()


def test_condition_arrays_are_independently_owned():
    mixed = np.zeros((5, 7), dtype=np.float32)
    mixed[1:4, 1:6] = 1
    for grass in (mixed * 0, mixed * 0 + 1, mixed):
        ratio = np.zeros((3, *grass.shape))
        ratio[1] = np.arange(grass.size).reshape(grass.shape)
        controls = turf.condition(grass, ratio, 0.5)
        arrays = (controls.physical, controls.colour, controls.near_response)
        for index, array in enumerate(arrays):
            for other in arrays[index + 1:]:
                assert not np.shares_memory(array, other)
        original = controls.physical.copy()
        original_colour = controls.colour.copy()
        controls.near_response[:] = 2
        assert np.array_equal(controls.physical, original)
        assert np.array_equal(controls.colour, original_colour)
        controls.colour[:] = 3
        assert np.array_equal(controls.physical, original)


def test_grass_works_its_way_into_a_wood_and_thins_with_the_shade():
    cell = 0.5
    canopy = np.zeros((400, 400), np.float32)
    canopy[:, 150:] = 18.0  # open ground on the left, a wood on the right
    shade = turf.woodland(canopy, cell)
    sward = turf.shade_sward(shade, canopy, cell, seed=1)

    assert shade[:, :140].max() == 0 and sward[:, :140].all()  # the open keeps all its grass
    edge = sward[:, 152:160].mean()
    deep = sward[:, 300:].mean()
    assert edge > 0.7 and edge > deep + 0.15  # the wood's edge is still mostly grass
    assert 0.35 < deep < 0.65  # the deep shade keeps clumps, not a lawn and not bare litter
    assert shade[:, 300:].min() == 1.0
