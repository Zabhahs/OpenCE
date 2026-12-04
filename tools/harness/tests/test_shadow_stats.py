"""The real debug.shadow_stats (port/linux/game/shadow_stats.c): what the object shadow pass did with each object,
counted by outcome, and each unit's line with how far it moved."""

import re
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from harness import CHECK_FAILED, build, mutated, read, run  # noqa: E402

CASES = ["outcomes", "unit-line", "disabled"]

# a fault in shadow_stats.c and the case that must catch it
NEGATIVE_CONTROLS = {
    # a caster's shadow left begun for the next object, which then counts as drawn with its receivers
    "begun-kept": (("\tshadow_stats.begun = FALSE;\n}", "}"), "outcomes"),
    # a shadow with no silhouette drawn counted by its receivers instead
    "silhouette-unchecked": (("else if (!shadow_stats.silhouette_parts)", "else if (0)"), "outcomes"),
    # the frame an object was seen in not kept: never a distance moved
    "frame-unkept": (("\t\tshadow_stats.center_frames[absolute_index] = render.frame_index;\n", ""), "unit-line"),
}


def generated(fault=None):
    code = read("port/linux/game/shadow_stats.c")
    code = re.sub(r"^#include .*$", "", code, flags=re.M)
    if fault:
        code = mutated(code, *fault)
    return (("under_test.inc", code + "\n"),)


@pytest.mark.parametrize("case", CASES)
def test_case(case):
    status, output = run(build("shadow_stats", generated()), case)
    assert status == 0, output


@pytest.mark.parametrize("control", NEGATIVE_CONTROLS)
def test_negative_control(control):
    fault, case = NEGATIVE_CONTROLS[control]
    status, output = run(build("shadow_stats", generated(fault)), case)
    assert status == CHECK_FAILED, f"shadow_stats.c with a fault ({control}) passed '{case}': the test cannot see it"
