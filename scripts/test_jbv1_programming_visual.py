"""Portable full-glyph and palette negatives; no app, device or private image."""
from pathlib import Path
import sys
import unittest

import numpy as np

sys.path.insert(0, str(Path(__file__).resolve().parent / "bench"))
from jbv1_programming_visual import observe_laser_enabled  # noqa: E402


BOUNDS = (10, 8, 40, 40)


def fixture(color=(204, 0, 0)):
    """Draw independent elementary capital F and L on a black label field."""
    image = np.zeros((48, 56, 3), dtype=np.uint8)
    image[18:37, 12:15] = color       # F stem
    image[18:21, 12:24] = color       # F top
    image[26:29, 12:23] = color       # F middle
    image[18:37, 27:30] = color       # L stem
    image[34:37, 27:39] = color       # L base
    return image


class LaserVisualTests(unittest.TestCase):
    def observe(self, image, **kwargs):
        return observe_laser_enabled(image, BOUNDS, text="FL", **kwargs)

    def unknown(self, image, **kwargs):
        result = self.observe(image, **kwargs)
        self.assertIsNone(result["laser_enabled"])
        self.assertFalse(result["qualified"])
        return result

    def test_complete_glyph_independently_distinguishes_both_native_palettes(self):
        for color, enabled in (((204, 0, 0), True), ((48, 48, 48), False)):
            with self.subTest(color=color):
                result = self.observe(fixture(color))
                self.assertIs(result["laser_enabled"], enabled)
                self.assertTrue(result["qualified"])
                self.assertEqual([glyph["letter"] for glyph in result["glyphs"]], ["F", "L"])
                self.assertTrue(all(glyph["missing_pixels"] == glyph["extra_pixels"] == 0
                                    for glyph in result["glyphs"]))

    def test_antialiasing_does_not_fill_missing_strokes_or_change_the_palette(self):
        for core, fringe, enabled in (((204,0,0), (85,0,0), True),
                                     ((48,48,48), (20,20,20), False)):
            image=fixture(core)
            image[18:37,11]=fringe
            image[18:37,26]=fringe
            self.assertIs(self.observe(image)["laser_enabled"],enabled)
            image[23,12]=0
            self.unknown(image)

    def test_observed_gray_plateau_with_one_pixel_33_fringe_is_complete(self):
        image=fixture((48,48,48))
        core=np.any(image,axis=2)
        padded=np.pad(core,1)
        fringe=np.zeros_like(core)
        for y in range(3):
            for x in range(3):fringe|=padded[y:y+core.shape[0],x:x+core.shape[1]]
        image[fringe&~core]=(33,33,33)
        result=self.observe(image)
        self.assertIs(result["laser_enabled"],False)
        self.assertEqual(result["foreground_pixels"],192)
        self.assertTrue(all(g["missing_pixels"]==g["extra_pixels"]==0 for g in result["glyphs"]))

    def test_dim_wrong_arms_and_partial_or_solid_gray_still_reject(self):
        for core,dim in (((48,48,48),(33,33,33)),((204,0,0),(85,0,0))):
            for region in ((slice(34,37),slice(15,24)),(slice(26,29),slice(30,39)),
                           (slice(30,32),slice(19,21))):
                with self.subTest(core=core,region=region):
                    image=fixture(core);image[region]=dim;self.unknown(image)
        for removed in ((slice(18,21),slice(15,24)),(slice(34,37),slice(30,39))):
            image=fixture((48,48,48));image[removed]=0;self.unknown(image)
        image=fixture((48,48,48));image[18:37,12:24]=(48,48,48);self.unknown(image)
        self.unknown(fixture((51,51,51)))

    def test_partial_or_missing_f_and_l_never_become_state_observations(self):
        for removed in ((slice(18,21),slice(15,24)), (slice(26,29),slice(15,23)),
                        (slice(34,37),slice(30,39)), (slice(18,37),slice(27,30)),
                        (slice(24,25),slice(13,14))):
            with self.subTest(removed=removed):
                image=fixture()
                image[removed]=0
                self.unknown(image)

    def test_shared_native_pose_rejects_single_and_paired_column_amputation(self):
        for color in ((204,0,0),(48,48,48)):
            for columns in ((23,), (38,), (23,38)):
                with self.subTest(color=color,columns=columns):
                    image=fixture(color)
                    for column in columns:image[:,column]=0
                    self.unknown(image)
            image=fixture(color)
            shifted=np.zeros_like(image);shifted[:,1:]=image[:,:-1]
            self.unknown(shifted)
            result=observe_laser_enabled(fixture(color),(9,8,40,40),text="FL")
            self.assertIsNone(result["laser_enabled"])

    def test_solid_patches_blank_crop_and_extra_components_are_unknown(self):
        self.unknown(np.zeros_like(fixture()))
        image=fixture();image[18:37,12:24]=(204,0,0)
        self.unknown(image)
        image=fixture();image[18:37,27:39]=(204,0,0)
        self.unknown(image)
        image=fixture();image[12:14,20:22]=(204,0,0)
        self.unknown(image)

    def test_wrong_letters_serif_style_and_duplicate_glyphs_are_unknown(self):
        image=fixture();image[34:37,12:24]=(204,0,0)  # E instead of F
        self.unknown(image)
        image=fixture();image[18:20,10:17]=(204,0,0)  # Serif-like additions
        self.unknown(image)
        image=fixture();image[24:26,30:35]=(204,0,0)  # Extra arm on L
        self.unknown(image)
        image=np.zeros((48,100,3),dtype=np.uint8)
        image[:,:56]=fixture()
        image[:,44:100]=np.maximum(image[:,44:100],fixture())
        result=observe_laser_enabled(image,(10,8,84,40),text="FL")
        self.assertIsNone(result["laser_enabled"])

    def test_wrong_mixed_and_brightness_only_colors_never_establish_a_bit(self):
        for color in ((255,0,0),(160,0,0),(51,0,0),(204,51,0),(0,204,0),(128,128,128),(30,30,30),(0,0,204)):
            with self.subTest(color=color):
                self.unknown(fixture(color))
        image=fixture();image[18:37,27:39]=fixture((48,48,48))[18:37,27:39]
        self.unknown(image)

    def test_other_colors_outside_the_complete_candidate_do_not_poison_its_glyph(self):
        for color, enabled in (((204,0,0),True),((48,48,48),False)):
            for artifact in ((25,25,25) if enabled else (80,80,80),
                             (0,0,100),(48,48,48) if enabled else (204,0,0)):
                with self.subTest(color=color,artifact=artifact):
                    image=fixture(color)
                    image[10:15,14:19]=artifact
                    result=self.observe(image)
                    self.assertIs(result["laser_enabled"],enabled)
                    self.assertTrue(all(glyph["missing_pixels"] == glyph["extra_pixels"] == 0
                                        for glyph in result["glyphs"]))

    def test_foreign_colors_in_strokes_are_holes_and_same_palette_artifacts_remain_extra(self):
        for color in ((25,25,25),(48,48,48),(0,0,204),(0,0,0)):
            image=fixture();image[23,13]=color
            self.unknown(image)
        image=fixture();image[10:15,14:19]=(204,0,0)
        self.unknown(image)
        image=fixture((48,48,48));image[10:15,14:19]=(48,48,48)
        self.unknown(image)

    def test_two_complete_palette_candidates_are_ambiguous_even_with_each_full_glyph(self):
        image=np.zeros((48,100,3),dtype=np.uint8)
        image[:,:56]=fixture()
        image[:,44:100]=np.maximum(image[:,44:100],fixture((48,48,48)))
        result=observe_laser_enabled(image,(10,8,84,40),text="FL")
        self.assertIsNone(result["laser_enabled"])
        self.assertFalse(result["qualified"])

    def test_foreign_extra_arms_and_counter_ink_inside_tight_glyph_envelope_are_unknown(self):
        for core, foreign in (((204,0,0),(48,48,48)),((48,48,48),(204,0,0))):
            for region in ((slice(34,37),slice(15,24)),   # F becomes mixed-color E
                           (slice(26,29),slice(30,39)),   # extra arm on L
                           (slice(30,32),slice(19,21)),   # isolated ink inside F's open counter
                           (slice(23,25),slice(25,26))):  # foreign ink between letters
                with self.subTest(core=core,region=region):
                    image=fixture(core)
                    image[region]=foreign
                    self.unknown(image)

    def test_background_and_clipped_or_bad_bounds_remain_unknown(self):
        image=fixture();image[np.max(image,axis=2)==0]=(10,10,10)
        self.unknown(image)
        for bounds in ((12,8,40,40),(-1,8,40,40),(10,8,9,40),(10,8,100,40),(True,8,40,40)):
            result=observe_laser_enabled(fixture(),bounds,text="FL")
            self.assertIsNone(result["laser_enabled"])
        self.assertIsNone(observe_laser_enabled(fixture().astype(float),BOUNDS,text="FL")["laser_enabled"])

    def test_other_texts_and_a_complete_glyph_of_another_shape_are_not_equivalent(self):
        for text in ("L","FL-R","L-R","F L","fl","FL ",None):
            result=observe_laser_enabled(fixture(),BOUNDS,text=text)
            self.assertIsNone(result["laser_enabled"])
        image=fixture();image[18:37,12:24]=0
        image[18:21,12:24]=(204,0,0);image[18:37,17:20]=(204,0,0)  # T
        self.unknown(image)


if __name__ == "__main__":
    unittest.main()
