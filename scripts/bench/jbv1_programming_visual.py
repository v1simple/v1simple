"""Independent native-PNG reading of the qualified JBV1 Laser label.

The current configuration uses the complete bold ``FL`` label on black.
Front enable changes its palette, while fast/rear settings determine its text.
This reader never accepts an expected detector bit or uses that bit to fill a
missing optical observation. It contains no app font, raster asset or capture.
"""
from __future__ import annotations

import numpy as np


LASER_RESOURCE_ID = "com.johnboysoftware.jbv1:id/tvLaserEnabled"
SUPPORTED_LASER_TEXTS = ("FL",)
ACTIVE_RGB = (204, 0, 0)
# The qualified black background composites ARGB 0x60808080 to RGB 48.
INACTIVE_RGB = (48, 48, 48)
# This reader is qualified for the current native 30x32 label only. The two
# complete 12x19 glyphs share one fixed pose; fitting each component's tight
# box independently could normalize an amputated rightmost column into a
# narrower, apparently complete letter.
LABEL_SIZE = (30, 32)
GLYPH_POSES = ((2, 10, 14, 29), (17, 10, 29, 29))


def _components(mask):
    remaining = set(zip(*np.nonzero(mask)))
    result = []
    while remaining:
        start = remaining.pop()
        pending, pixels = [start], [start]
        while pending:
            y, x = pending.pop()
            for neighbor in ((y-1, x), (y+1, x), (y, x-1), (y, x+1)):
                if neighbor in remaining:
                    remaining.remove(neighbor)
                    pending.append(neighbor)
                    pixels.append(neighbor)
        ys, xs = zip(*pixels)
        result.append((min(xs), min(ys), max(xs)+1, max(ys)+1, pixels))
    return sorted(result, key=lambda item: item[0])


def _letter_fit(mask, letter):
    """Require every stroke and the empty spaces of a full rectilinear F/L."""
    height, width = mask.shape
    if (height, width) != (19, 12):
        return None
    vertical = max(2, round(width/4))
    horizontal = max(2, round(height/6))
    wanted = np.zeros_like(mask)
    wanted[:, :vertical] = True
    if letter == "F":
        wanted[:horizontal, :] = True
        middle = round(height*.42)
        wanted[middle:middle+horizontal, :round(width*.92)] = True
    else:
        wanted[-horizontal:, :] = True
    missing = int(np.count_nonzero(wanted & ~mask))
    extra = int(np.count_nonzero(mask & ~wanted))
    return {"letter": letter, "width": width, "height": height,
            "expected_pixels": int(wanted.sum()), "observed_pixels": int(mask.sum()),
            "missing_pixels": missing, "extra_pixels": extra,
            "complete": missing == 0 and extra == 0}


def observe_laser_enabled(rgb, bounds, *, text):
    """Read a complete qualified label's color, returning Unknown on ambiguity.

    ``rgb`` is the original uint8 native screenshot. ``bounds`` and ``text``
    must come from its independently bracketed visible XML node. The caller
    owns package, version, foreground, helper, clock and screenshot provenance.
    Only the current FL/black configuration is supported; no other text or
    background is inferred to be equivalent.
    """
    result = {"laser_enabled": None, "qualified": False, "text": text,
              "scope": "native 30x32 FL label with shared 12x19 glyph pose and fixed palette on black",
              "bounds": list(bounds) if isinstance(bounds, (tuple, list)) else None}

    def unknown(reason):
        return {**result, "reason": reason}

    image = np.asarray(rgb)
    if (text not in SUPPORTED_LASER_TEXTS or image.dtype != np.uint8 or image.ndim != 3
            or image.shape[2] != 3 or not isinstance(bounds, (tuple, list)) or len(bounds) != 4
            or any(type(value) is not int for value in bounds)):
        return unknown("unsupported label, native RGB data or XML bounds")
    left, top, right, bottom = bounds
    if not (0 <= left < right <= image.shape[1] and 0 <= top < bottom <= image.shape[0]
            and (right-left, bottom-top) == LABEL_SIZE):
        return unknown("label bounds are outside the native screenshot or qualified size range")
    crop = image[top:bottom, left:right].astype(np.int16)
    black = np.max(crop, axis=2) <= 2
    result["black_fraction"] = float(black.mean())
    if result["black_fraction"] < .5:
        return unknown("label background is not the qualified black field")
    candidates = []
    for state, name, color in ((True, "active_red", ACTIVE_RGB), (False, "inactive_gray", INACTIVE_RGB)):
        plateau = np.max(np.abs(crop-np.asarray(color)), axis=2) <= 1
        if int(plateau.sum()) < 12:
            continue
        if state:
            line = (crop[:, :, 1] <= 2) & (crop[:, :, 2] <= 2) & (crop[:, :, 0] <= color[0]+1)
            coverage = crop[:, :, 0]/color[0]
        else:
            line = (np.max(crop, axis=2)-np.min(crop, axis=2) <= 1) & (np.max(crop, axis=2) <= color[0]+1)
            coverage = crop.mean(axis=2)/color[0]
        # Judge the whole glyph in each observed palette. Unrelated colors
        # elsewhere in the XML box do not belong to this candidate's mask.
        # A foreign-colored stroke becomes a hole, never a filled observation.
        # In the translucent native gray text, edge coverage is not a linear
        # rescaling of the opaque red text. Its complete strokes are observed
        # at the native plateau; gray33 is a fringe, not another hard stroke.
        mask = line & ((coverage >= .5) if state else plateau)
        components = _components(mask)
        if len(components) != 2:
            continue
        first, second = components
        if tuple(tuple(int(value) for value in component[:4])
                 for component in components) != GLYPH_POSES:
            continue
        # The empty spaces between and inside the letters must also belong to
        # this palette's black-to-glyph field. Foreign ink here could turn F
        # into E or add a visible arm while leaving the candidate mask intact.
        # Decoration outside this tight envelope does not identify the label.
        if not bool(line[first[1]:first[3], first[0]:second[2]].all()):
            continue
        fits = [_letter_fit(mask[y1:y2, x1:x2], letter)
                for (x1, y1, x2, y2, _pixels), letter in zip(components, "FL")]
        if any(fit is None or not fit["complete"] for fit in fits):
            continue
        # Low-coverage ink may border the observed full strokes by one pixel.
        # It may not add an E arm or occupy the open counter/gap. Judge every
        # nonblack color here, including dim ink below the hard-mask cutoff.
        padded = np.pad(mask, 1)
        fringe = np.zeros_like(mask)
        for y in range(3):
            for x in range(3):
                fringe |= padded[y:y+mask.shape[0], x:x+mask.shape[1]]
        envelope = np.zeros_like(mask)
        envelope[first[1]:first[3], first[0]:second[2]] = True
        if bool((envelope & ~black & ~fringe).any()):
            continue
        candidates.append({"laser_enabled": state, "palette": name, "plateau_pixels": int(plateau.sum()),
                           "foreground_pixels": int(mask.sum()), "glyphs": fits,
                           "fringe_pixels": int((envelope & ~black & ~mask).sum()),
                           "maximum_fringe_distance_pixels": 1})
    if len(candidates) != 1:
        return unknown("no unique complete FL glyph in a qualified native palette")
    return {**result, **candidates[0], "qualified": True,
            "reason": "complete FL glyph and observed native palette agree"}
