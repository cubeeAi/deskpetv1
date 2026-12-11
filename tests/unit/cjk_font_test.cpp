#include "display/text_render.h"
#include "display/oled_display.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

Ssd1306Display g_display;
// 检查生产查找器的区间边界；实际绘制仍通过正式 draw_tiny_text 入口执行。
const uint8_t *find_cjk_glyph(uint32_t codepoint);

// 测试基准读取原始 24 字节资源，独立按逐行两字节解释。
std::vector<uint8_t> load(const std::string &path)
{
    std::ifstream input(path, std::ios::binary);
    assert(input);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// 生成 UTF-8 输入，覆盖全部已支持的 BMP 汉字与标点。
std::string utf8(uint32_t cp)
{
    return {static_cast<char>(0xe0 | (cp >> 12)),
            static_cast<char>(0x80 | ((cp >> 6) & 63)),
            static_cast<char>(0x80 | (cp & 63))};
}

// 黄金图只依赖旧位图及面板坐标，不复用生产连续位读取算法。
void check_frame(const uint8_t *old, uint32_t cp, int scale, int x, int y, uint8_t color)
{
    std::array<uint8_t, 128 * 64> expected;
    expected.fill(color ? 0 : 1);
    g_display.pixels = expected;
    for (int row = 0; row < 12; ++row) for (int col = 0; col < 12; ++col) {
        if (!(old[row * 2 + col / 8] & (0x80 >> (col % 8)))) continue;
        for (int dy = 0; dy < scale; ++dy) for (int dx = 0; dx < scale; ++dx) {
            const int px = x + col * scale + dx, py = y + row * scale + dy;
            if (px >= 0 && px < 128 && py >= 0 && py < 64) expected[py * 128 + px] = color ? 1 : 0;
        }
    }
    draw_tiny_text(x, y, utf8(cp), color, scale);
    assert(g_display.pixels == expected);
    assert(tiny_text_width(utf8(cp), scale) == 13 * scale);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    struct Range { const char *name; uint32_t first; uint32_t last; };
    unsigned glyphs = 0, frames = 0;
    for (const auto &range : {Range{"3000_303f", 0x3000, 0x303f},
                             Range{"3400_9fff", 0x3400, 0x9fff},
                             Range{"ff00_ffef", 0xff00, 0xffef}}) {
        const std::string path = std::string(argv[1]) + "/cjk_" + range.name + "_12";
        const auto old = load(path + ".bin");
        const auto packed = load(path + "_packed.bin");
        const size_t count = range.last - range.first + 1;
        assert(old.size() == count * 24 && packed.size() == count * 18);
        const uint8_t *base = find_cjk_glyph(range.first);
        assert(base && std::equal(packed.begin(), packed.end(), base));
        for (uint32_t cp = range.first; cp <= range.last; ++cp) {
            assert(find_cjk_glyph(cp) == base + (cp - range.first) * 18);
            check_frame(&old[(cp - range.first) * 24], cp, 1, 5, 4, 1);
            ++glyphs;
        }
        // 对首、中、尾字形验证缩放、黑色擦除、负坐标及屏幕边缘裁剪。
        for (uint32_t cp : {range.first, (range.first + range.last) / 2, range.last}) {
            for (int scale : {1, 2, 3}) for (uint8_t color : {0, 1}) {
                for (const auto &pos : {std::pair<int,int>{5,4}, {-3,-2}, {123,60}}) {
                    check_frame(&old[(cp - range.first) * 24], cp, scale, pos.first, pos.second, color);
                    ++frames;
                }
            }
        }
    }
    for (uint32_t cp : {0x2fffU, 0x3040U, 0x33ffU, 0xa000U, 0xfeffU, 0xfff0U}) assert(!find_cjk_glyph(cp));
    assert(glyphs == 27952);
    std::cout << glyphs << " glyph golden frames and " << frames << " scaled/clipped/color frames passed\n";
}
