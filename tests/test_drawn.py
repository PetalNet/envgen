"""Nothing drawn on the ground copies an aerial picture."""
import numpy as np

from envgen import drawn, surface


def test_noise_is_the_same_place_for_place_across_tiles():
    whole = drawn.waves(0.5, 99.5, 1.0, (100, 200), drawn.TONE_WAVES, 7)
    east = drawn.waves(100.5, 99.5, 1.0, (100, 100), drawn.TONE_WAVES, 7)
    assert np.allclose(whole[:, 100:], east, atol=1e-4)
    assert whole.std() > 0.02


def test_grass_tone_keeps_the_mean_and_none_of_the_pictures_detail():
    rng = np.random.default_rng(0)
    picture = np.array([0.06, 0.09, 0.04])[:, None, None] * np.ones((3, 256, 256))
    picture[:, 100:110, :] *= 3  # a track across the field, as a photo would show it
    picture *= rng.uniform(0.8, 1.2, (1, 256, 256))
    mean = picture.reshape(3, -1).mean(axis=1)
    tone = drawn.grass_tone(picture, np.ones((256, 256)), mean, 0, 0, 1.0, 7)
    assert np.allclose(tone.reshape(3, -1).mean(axis=1), mean, rtol=0.08)
    fine = lambda values: (values - np.stack([drawn.ndimage.gaussian_filter(b, 6) for b in values])).ravel()
    assert abs(np.corrcoef(fine(picture), fine(tone))[0, 1]) < 0.05


def test_lawn_signal_is_as_strong_as_the_photo_and_elsewhere():
    rng = np.random.default_rng(1)
    ratio = drawn.ndimage.gaussian_filter(rng.standard_normal((3, 300, 300)), (0, 4, 4))
    made = drawn.lawn_signal(ratio, np.ones((300, 300)), 0, 0, 0.5, 7)
    before, after = ratio[1] - ratio[0], made[1] - made[0]
    low, high = np.percentile(before, [5, 95])
    assert after.min() >= low - 1e-4 and after.max() <= high + 1e-4
    assert abs(np.corrcoef(before.ravel(), after.ravel())[0, 1]) < 0.15


def test_far_ground_is_clean_areas_of_the_classes_colours():
    labels = np.zeros((200, 200), np.uint8)
    labels[:, 120:] = 1
    labels[20:26, 20:26] = 1  # a speck, too small to be a lot
    means = [[0.05, 0.09, 0.03], [0.2, 0.2, 0.2]]
    colour = drawn.far_ground(labels, ["grass", "paved"], means, np.zeros((200, 200)), 0, 0, 4.0, 7)
    assert np.allclose(colour[:, 23, 23] / colour[1, 23, 23], np.array(means[0]) / 0.09, atol=0.02)
    assert np.allclose(colour[0, 100, 170], 0.2, rtol=0.25)


def test_outlines_are_evened_and_narrow_paths_survive():
    rng = np.random.default_rng(2)
    labels = np.zeros((300, 300), np.uint8)
    edge = 200 + rng.integers(-4, 5, 300)
    for row in range(300):
        labels[row, edge[row]:] = 1
    labels[:, 60:65] = 1  # a path 2.5 m wide
    smooth = surface.smooth_outlines(labels, 2, 0.5)
    where = np.argmax(smooth[20:280, 120:] == 1, axis=1)
    assert np.abs(np.diff(where)).max() <= 1 and where.std() < 1.5
    width = (smooth[20:280, 40:90] == 1).sum(axis=1)
    assert width.min() >= 4 and width.max() <= 6


def test_a_dry_field_is_not_paving():
    linear = np.full((3, 80, 160), 0.3, np.float32)  # grey paving
    linear[:, :, 80:] = np.array([0.30, 0.24, 0.17])[:, None, None]  # tan stubble
    field = drawn.dry_fields(linear, np.ones((80, 160), bool), 4.0)
    assert not field[:, :60].any() and field[:, 100:].all()
