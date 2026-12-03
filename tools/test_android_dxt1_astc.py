"""Android's DXT1 textures as ASTC 4x4 blocks, against a reference ASTC decoder.

The Mali driver has ASTC and no S3TC, so port/linux/src/xbox_textures.c gives it
each DXT1 block as an ASTC block with the same two colors and the same
indices (dxt1_astc_block). Nothing on the build machine draws with them, so
this decodes the blocks it makes with a decoder that is not the port's (Arm's
astcenc, or the texture2ddecoder module) and compares every texel with the
port's own DXT1 decoder, the one a driver without ASTC is given.

The blocks: random colors and indices; colors in the order that makes the
three-color mode, with and without its transparent index; equal colors (what
a flat block is stored as); and pairs of the primaries, greys and extremes.

Without a reference decoder the test is skipped, unless
HALO_REQUIRE_ASTC_REFERENCE is set (the workflow sets it).
"""
from pathlib import Path
import os
import shutil
import subprocess
import pytest
from harness import function, mutated

ROOT = Path(__file__).resolve().parents[1]
BLOCKS_ACROSS = 64
# a third of the way between two colors is 21/64 in ASTC and 1/3 in DXT1, and
# the transparent blocks keep 7 bits of each color: 2 of 255 at most
TOLERANCE = 3

FIXTURE = r'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int BOOL;
#define TRUE 1
#define FALSE 0
/* UNDER TEST */
static unsigned long seed = 20261203UL;
static unsigned long next(void)
{
	seed = (seed * 1664525UL + 1013904223UL) & 0xffffffffUL;
	return seed >> 8;
}
static unsigned char *blocks;
static unsigned long count;
static void add(unsigned long c0, unsigned long c1, unsigned long indices)
{
	unsigned char *block = blocks + count++ * 8;

	block[0] = (unsigned char)c0; block[1] = (unsigned char)(c0 >> 8);
	block[2] = (unsigned char)c1; block[3] = (unsigned char)(c1 >> 8);
	block[4] = (unsigned char)indices; block[5] = (unsigned char)(indices >> 8);
	block[6] = (unsigned char)(indices >> 16); block[7] = (unsigned char)(indices >> 24);
}
/* indices that are never 3 (the three-color mode's transparent one) */
static unsigned long opaque_indices(void)
{
	unsigned long indices = 0, texel;

	for (texel = 0; texel < 16; texel++)
		indices |= (next() % 3) << (texel * 2);
	return indices;
}
int main(int argc, char **argv)
{
	static const unsigned long colors[16] = { 0x0000, 0xffff, 0x8410, 0x8400, 0x8000, 0xf800, 0x07e0, 0x001f,
		0xffe0, 0xf81f, 0x07ff, 0x4208, 0xc618, 0x0001, 0x0020, 0x0800 };
	unsigned long index, other, width, height, x, y;
	unsigned char *astc, header[16];
	unsigned long *expected;
	FILE *file;

	if (argc != 3)
		return 2;
	blocks = malloc(8 * 8192);
	for (index = 0; index < 2048; index++)
	{
		unsigned long c0 = next() & 0xffff, c1 = next() & 0xffff;

		add(c0, c1, (next() << 16) ^ next());
	}
	for (index = 0; index < 1024; index++)
	{
		unsigned long c0 = next() & 0xffff, c1 = next() & 0xffff;

		add(c0 < c1 ? c0 : c1, c0 < c1 ? c1 : c0, opaque_indices());
	}
	for (index = 0; index < 256; index++)
	{
		unsigned long c0 = next() & 0xffff;

		add(c0, c0, (next() << 16) ^ next());
	}
	for (index = 0; index < 256; index++)
	{
		unsigned long c0 = next() & 0xffff;

		add(c0, c0, index & 1 ? opaque_indices() : 0);
	}
	for (index = 0; index < 16; index++)
	{
		for (other = 0; other < 16; other++)
			add(colors[index], colors[other], index == other ? 0x55555555UL * (other & 3) : 0x1b1b1b1bUL);
	}
	if (count % BLOCKS_ACROSS)
		return 2;
	width = BLOCKS_ACROSS * 4;
	height = count / BLOCKS_ACROSS * 4;
	astc = malloc(count * 16);
	dxt1_astc_level(blocks, width, height, astc);
	memset(header, 0, sizeof(header));
	header[0] = 0x13; header[1] = 0xab; header[2] = 0xa1; header[3] = 0x5c;
	header[4] = 4; header[5] = 4; header[6] = 1;
	header[7] = (unsigned char)width; header[8] = (unsigned char)(width >> 8);
	header[10] = (unsigned char)height; header[11] = (unsigned char)(height >> 8);
	header[13] = 1;
	file = fopen(argv[1], "wb");
	fwrite(header, 1, sizeof(header), file);
	fwrite(astc, 16, count, file);
	fclose(file);
	expected = malloc(width * height * sizeof(unsigned long));
	for (index = 0; index < count; index++)
	{
		unsigned long texels[16];

		dxt_color_block(blocks + index * 8, TRUE, texels);
		for (y = 0; y < 4; y++)
		{
			for (x = 0; x < 4; x++)
				expected[(index / BLOCKS_ACROSS * 4 + y) * width + index % BLOCKS_ACROSS * 4 + x] = texels[y * 4 + x];
		}
	}
	file = fopen(argv[2], "wb");
	for (index = 0; index < width * height; index++)
	{
		unsigned char texel[4];

		texel[0] = (unsigned char)(expected[index] >> 16); texel[1] = (unsigned char)(expected[index] >> 8);
		texel[2] = (unsigned char)expected[index]; texel[3] = (unsigned char)(expected[index] >> 24);
		fwrite(texel, 1, 4, file);
	}
	fclose(file);
	fwrite(blocks, 8, count, stdout);
	return 0;
}
'''

NEGATIVE_CONTROLS = {
    # the two colors between the endpoints exchanged
    "thirds-exchanged": ("four_weights[4] = { 0, 3, 1, 2 }", "four_weights[4] = { 0, 3, 2, 1 }"),
    # the endpoints as DXT1 has them, whichever is greater: the decoder then
    # exchanges some and blends their blue into red and green
    "endpoint-order": ("swap = sums[1] < sums[0];", "swap = FALSE;"),
    # the transparent texels drawn
    "transparent-drawn": ("weights[texel * 2 + 1] = index != 3 ? 2 : 0;", "weights[texel * 2 + 1] = 2;"),
}


def under_test(fault=None):
    source = (ROOT / "port/linux/src/xbox_textures.c").read_text(encoding="latin-1")
    code = "\n".join(function(source, name) for name in ["expand5", "expand6", "argb", "color565", "mix",
        "dxt_color_block", "astc_bits", "astc_trits_unpacked", "astc_trit_weights", "dxt1_astc_block",
        "dxt1_astc_level"])
    if fault:
        code = mutated(code, *fault)
    return code


def reference_decoder():
    """A function from an .astc file's path and size to its RGBA texels, or None."""
    for name in ("astcenc", "astcenc-native", "astcenc-sse2", "astcenc-avx2", "astcenc-neon"):
        tool = shutil.which(name)
        if tool:
            def with_astcenc(path, width, height, tool=tool):
                from PIL import Image
                image = path.with_suffix(".png")
                result = subprocess.run([tool, "-dl", str(path), str(image)], capture_output=True, text=True)
                assert result.returncode == 0, result.stdout + result.stderr
                picture = Image.open(image).convert("RGBA")
                assert picture.size == (width, height)
                return picture.tobytes()
            return with_astcenc
    try:
        import texture2ddecoder
    except ImportError:
        return None

    def with_module(path, width, height):
        texels = bytearray(texture2ddecoder.decode_astc(path.read_bytes()[16:], width, height, 4, 4))
        texels[0::4], texels[2::4] = texels[2::4], texels[0::4]
        return bytes(texels)
    return with_module


def differences(tmp_path, fault=None):
    """The texels the reference decoder and the DXT1 decoder disagree on, as text; none is ''."""
    decode = reference_decoder()
    if not decode:
        if os.environ.get("HALO_REQUIRE_ASTC_REFERENCE"):
            pytest.fail("no reference ASTC decoder (astcenc, or the texture2ddecoder module)")
        pytest.skip("a reference ASTC decoder is required (astcenc, or the texture2ddecoder module)")
    compiler = shutil.which("clang")
    if not compiler:
        pytest.skip("clang required")
    source = tmp_path / "dxt1_astc.c"
    source.write_text(FIXTURE.replace("/* UNDER TEST */", under_test(fault)).replace("BLOCKS_ACROSS", str(BLOCKS_ACROSS)))
    executable = tmp_path / ("dxt1_astc.exe" if os.name == "nt" else "dxt1_astc")
    target = ["--target=i686-pc-windows-msvc", "-fuse-ld=lld", "-D_CRT_SECURE_NO_WARNINGS"] if os.name == "nt" else ["-m32"]
    result = subprocess.run([compiler, *target, "-std=gnu99", "-O1", str(source), "-o", str(executable)],
        capture_output=True, text=True)
    assert result.returncode == 0, result.stderr
    astc, expected_path = tmp_path / "blocks.astc", tmp_path / "expected.rgba"
    result = subprocess.run([str(executable), str(astc), str(expected_path)], capture_output=True)
    assert result.returncode == 0, result.stderr
    blocks = result.stdout
    expected = expected_path.read_bytes()
    width = BLOCKS_ACROSS * 4
    height = len(expected) // 4 // width
    assert len(blocks) == width * height // 16 * 8 and height
    decoded = decode(astc, width, height)
    assert len(decoded) == len(expected)
    wrong, worst = [], 0
    for texel in range(width * height):
        want, got = expected[texel * 4:texel * 4 + 4], decoded[texel * 4:texel * 4 + 4]
        if want[3] == 0:
            difference = got[3]
        else:
            difference = max(abs(want[channel] - got[channel]) for channel in range(4))
        worst = max(worst, difference)
        if difference > TOLERANCE and len(wrong) < 8:
            x, y = texel % width, texel // width
            block = y // 4 * BLOCKS_ACROSS + x // 4
            wrong.append(f"block {block} ({blocks[block * 8:block * 8 + 8].hex()}) texel {x % 4},{y % 4}: "
                f"DXT1 {tuple(want)}, ASTC {tuple(got)}")
    return "\n".join(wrong), worst


def test_blocks_decode_as_their_dxt1(tmp_path):
    wrong, worst = differences(tmp_path)
    assert not wrong, f"worst difference {worst}:\n{wrong}"


@pytest.mark.parametrize("control", NEGATIVE_CONTROLS)
def test_negative_control(tmp_path, control):
    wrong, worst = differences(tmp_path, NEGATIVE_CONTROLS[control])
    assert wrong, f"the transcoder with a fault ({control}) passed: the test cannot see it"
