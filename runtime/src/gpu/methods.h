// NV4097 and transfer method IDs used by both graphics backends.
#pragma once
#include <cstdint>
namespace rsx {
enum Method : uint32_t {
    DMA_COLOR_B = 0x18C, DMA_COLOR_A = 0x194, DMA_ZETA = 0x198, DMA_REPORT = 0x1A8, DMA_COLOR_C = 0x1B4, DMA_COLOR_D = 0x1B8,
    RT_HORIZ = 0x200, RT_VERT = 0x204, RT_FORMAT = 0x208, PITCH_A = 0x20C, OFFSET_A = 0x210, OFFSET_ZETA = 0x214, OFFSET_B = 0x218, PITCH_B = 0x21C, RT_ENABLE = 0x220, PITCH_ZETA = 0x22C,
    PITCH_C = 0x280, PITCH_D = 0x284, OFFSET_C = 0x288, OFFSET_D = 0x28C, WINDOW_OFFSET = 0x2B8,
    ALPHA_TEST = 0x304, ALPHA_FUNC = 0x308, ALPHA_REF = 0x30C, BLEND_ENABLE = 0x310, BLEND_SRC = 0x314, BLEND_DST = 0x318, BLEND_COLOR = 0x31C, BLEND_EQUATION = 0x320, COLOR_MASK = 0x324,
    STENCIL_TEST = 0x328, STENCIL_MASK = 0x32C, STENCIL_FUNC = 0x330, STENCIL_REF = 0x334, STENCIL_FUNC_MASK = 0x338, STENCIL_FAIL = 0x33C, STENCIL_ZFAIL = 0x340, STENCIL_ZPASS = 0x344, STENCIL_BACK = 0x348, // + 0x20 for the back face
    BLEND_ENABLE_MRT = 0x36C, COLOR_MASK_MRT = 0x370, LOGIC_OP_ENABLE = 0x374, LOGIC_OP = 0x378, BLEND_COLOR2 = 0x37C, BOUNDS_TEST = 0x380, BOUNDS_MIN = 0x384, BOUNDS_MAX = 0x388, CLIP_MIN = 0x394, CLIP_MAX = 0x398,
    LINE_WIDTH = 0x3B8, SCISSOR_H = 0x8C0, SCISSOR_V = 0x8C4, SHADER_PROGRAM = 0x8E4, VIEWPORT_H = 0xA00, VIEWPORT_V = 0xA04, VIEWPORT_OFFSET = 0xA20, VIEWPORT_SCALE = 0xA30,
    POLY_OFFSET_FILL = 0xA68, DEPTH_FUNC = 0xA6C, DEPTH_WRITE = 0xA70, DEPTH_TEST = 0xA74, POLY_OFFSET_FACTOR = 0xA78, POLY_OFFSET_UNITS = 0xA7C, TEXCOORD_CONTROL = 0xB40, VP_UPLOAD = 0xB80,
    VTXBUF = 0x1680, VB_BASE_OFFSET = 0x1738, VB_BASE_INDEX = 0x173C, VTXFMT = 0x1740, CLEAR_REPORT = 0x17C8, COUNT_ENABLE = 0x17CC, GET_REPORT = 0x1800, BEGIN_END = 0x1808, ELEMENT_U16 = 0x180C, ELEMENT_U32 = 0x1810, VERTEX_BATCH = 0x1814, INLINE_ARRAY = 0x1818,
    INDEX_OFFSET = 0x181C, INDEX_FORMAT = 0x1820, INDEX_BATCH = 0x1824, POLY_MODE_FRONT = 0x1828, POLY_MODE_BACK = 0x182C, CULL_FACE = 0x1830, FRONT_FACE = 0x1834, CULL_ENABLE = 0x183C, TEX_CONTROL3 = 0x1840, TEX = 0x1A00,
    SHADER_CONTROL = 0x1D60, Z_CONTROL = 0x1D78, AA_CONTROL = 0x1D7C, SHADER_WINDOW = 0x1D88, CLEAR_DEPTH = 0x1D8C, CLEAR_COLOR = 0x1D90, CLEAR_BUFFERS = 0x1D94, RESTART_ENABLE = 0x1DAC, RESTART_INDEX = 0x1DB0,
    RENDER_ENABLE = 0x1E98, VP_LOAD = 0x1E9C, VP_START = 0x1EA0, POINT_SIZE = 0x1EE0, POINT_SPRITE = 0x1EE8, CONST_LOAD = 0x1EFC, CONST_DATA = 0x1F00, FREQ_OPERATION = 0x1FC0, SHADER_PACKER = 0x1FEC,
};

// What each method means to the renderer. Shared with the headless backend, which accepts
// everything the table knows (nothing of it can change a fill) and stops at the first draw.
// NOTED: recorded, listed at exit, no effect. EXPECT: only one value is implemented.
enum Kind : std::uint8_t { UNKNOWN, STATE, NOTED, TRIGGER, EXPECT };
struct Note { std::uint16_t from, to; Kind k; std::uint32_t value; const char* what; };
static const Note TABLE[] = {
    { 0x000, 0x000, NOTED, 0, "bind object" }, { 0x100, 0x100, NOTED, 0, "no operation" }, { 0x110, 0x110, NOTED, 0, "wait for idle (commands already run in order)" },
    { 0x180, 0x188, NOTED, 0, "notify and texture contexts (addresses carry their own location)" }, { 0x18C, 0x198, STATE }, { 0x19C, 0x1A4, NOTED, 0, "vertex and semaphore contexts" }, { 0x1A8, 0x1A8, STATE }, { 0x1AC, 0x1B0, NOTED, 0, "clip id and culling contexts" }, { 0x1B4, 0x1B8, STATE },
    { 0x200, 0x22C, STATE }, { 0x230, 0x230, NOTED, 0, "depth compression tag" }, { 0x234, 0x23C, NOTED, 0, "surface state" }, { 0x280, 0x28C, STATE }, { 0x2B8, 0x2B8, EXPECT, 0, "window offset" }, { 0x2BC, 0x2BC, EXPECT, 0, "window clip type" }, { 0x2C0, 0x2DC, NOTED, 0, "window clip rectangles" },
    { 0x300, 0x300, NOTED, 0, "dither (8-bit targets only)" }, { 0x304, 0x364, STATE }, { 0x368, 0x368, EXPECT, 0x1D01, "flat shading" }, { 0x36C, 0x388, STATE }, { 0x394, 0x398, STATE },
    { 0x3B0, 0x3B0, EXPECT, 0x00100000, "control 0 (floating-point depth)" }, { 0x3B8, 0x3B8, STATE }, { 0x3BC, 0x3BC, EXPECT, 0, "line smoothing" }, { 0x3C0, 0x3FC, NOTED, 0, "anisotropic spread" }, { 0x8C0, 0x8C4, STATE }, { 0x8CC, 0x8CC, NOTED, 0, "fog mode (no shipped program reads the fog input)" }, { 0x8D0, 0x8D4, NOTED, 0, "fog parameters" },
    { 0x8E4, 0x8E4, STATE }, { 0x900, 0x97C, NOTED, 0, "vertex texture units (no shipped vertex program samples; the translator stops on one that does)" }, { 0xA00, 0xA04, STATE }, { 0xA20, 0xA3C, STATE }, { 0xA60, 0xA60, EXPECT, 0, "polygon offset for points" }, { 0xA64, 0xA64, EXPECT, 0, "polygon offset for lines" }, { 0xA68, 0xA7C, STATE },
    { 0xB00, 0xB3C, NOTED, 0, "texture filter optimisation" }, { 0xB40, 0xB64, STATE }, { 0xB80, 0xBFC, TRIGGER }, { 0x142C, 0x142C, EXPECT, 0, "two-sided colours" }, { 0x1438, 0x1438, NOTED, 0, "clearing the depth culling memory" }, { 0x1450, 0x1450, NOTED, 0, "internal tuning" }, { 0x1478, 0x1478, EXPECT, 0, "user clip planes" }, { 0x147C, 0x14FC, STATE },
    { 0x1500, 0x15FC, TRIGGER }, { 0x1680, 0x16BC, STATE }, { 0x1710, 0x1714, NOTED, 0, "vertex cache invalidation (guest memory is tracked)" }, { 0x1718, 0x1718, NOTED, 0, "vertex cache invalidation" }, { 0x1738, 0x177C, STATE }, { 0x17C8, 0x17C8, TRIGGER }, { 0x17CC, 0x17CC, TRIGGER }, { 0x1800, 0x1800, TRIGGER }, { 0x1804, 0x1804, NOTED, 0, "depth culling statistics" },
    { 0x1808, 0x1818, TRIGGER }, { 0x181C, 0x1820, STATE }, { 0x1824, 0x1824, TRIGGER }, { 0x1828, 0x1834, STATE }, { 0x1838, 0x1838, EXPECT, 0, "polygon smoothing" }, { 0x183C, 0x187C, STATE }, { 0x1880, 0x18FC, TRIGGER }, { 0x1900, 0x193C, TRIGGER }, { 0x1940, 0x197C, TRIGGER }, { 0x1980, 0x19FC, TRIGGER }, { 0x1A00, 0x1BFC, STATE }, { 0x1C00, 0x1CFC, TRIGGER },
    { 0x1D00, 0x1D3C, NOTED, 0, "texture colour key" }, { 0x1D60, 0x1D60, STATE }, { 0x1D64, 0x1D64, NOTED, 0, "internal tuning" }, { 0x1D78, 0x1D7C, STATE }, { 0x1D80, 0x1D80, NOTED, 0, "surface compression" }, { 0x1D84, 0x1D84, NOTED, 0, "depth culling" }, { 0x1D88, 0x1D90, STATE }, { 0x1D94, 0x1D94, TRIGGER }, { 0x1D98, 0x1D9C, NOTED, 0, "clear rectangle" }, { 0x1DAC, 0x1DB0, STATE },
    { 0x1DB4, 0x1DB4, EXPECT, 0, "line stipple" }, { 0x1DB8, 0x1DB8, NOTED, 0, "line stipple pattern" }, { 0x1E40, 0x1E7C, TRIGGER }, { 0x1E94, 0x1E94, NOTED, 0, "vertex engine mode" }, { 0x1E98, 0x1E9C, TRIGGER }, { 0x1EA0, 0x1EA0, STATE }, { 0x1EA4, 0x1EAC, NOTED, 0, "depth culling limits" }, { 0x1EE0, 0x1EE0, STATE }, { 0x1EE4, 0x1EE4, EXPECT, 0, "point size attenuation" }, { 0x1EE8, 0x1EE8, STATE },
    { 0x1EF8, 0x1EF8, NOTED, 0, "vertex program time limit" }, { 0x1EFC, 0x1F7C, TRIGGER }, { 0x1FC0, 0x1FC0, STATE }, { 0x1FC4, 0x1FC4, EXPECT, 0x06144321, "vertex output routing" }, { 0x1FC8, 0x1FC8, EXPECT, 0xEDCBA987, "vertex output routing" }, { 0x1FCC, 0x1FCC, EXPECT, 0x6F, "vertex output routing" }, { 0x1FD0, 0x1FD0, EXPECT, 0x00171615, "vertex output routing" }, { 0x1FD4, 0x1FD4, EXPECT, 0x001B1A19, "vertex output routing" },
    { 0x1FD8, 0x1FD8, NOTED, 0, "texture cache invalidation (guest memory is tracked)" }, { 0x1FE0, 0x1FE8, NOTED, 0, "internal tuning" }, { 0x1FEC, 0x1FEC, STATE }, { 0x1FF0, 0x1FF4, NOTED, 0, "vertex attribute masks (taken from the programs)" }, { 0x1FF8, 0x1FF8, NOTED, 0, "vertex branch bits (the translator stops on a branch)" },
};
inline const Note* table_note(uint32_t m) { for (auto& n : TABLE) if (m >= n.from && m <= n.to) return &n; return nullptr; }
}
