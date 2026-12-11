#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstdio>

// 原显示头间接提供日志上下文，主机替身保留其调用契约。
inline constexpr char kTag[] = "font_test";
#define ESP_LOGE(tag, format, ...) do { (void)(tag); std::fprintf(stderr, format "\n", ##__VA_ARGS__); } while (0)

// 主机像素替身只实现生产文字渲染器调用的两种绘制操作。
// 坐标裁剪与 0/1 颜色语义沿用面板驱动，使用逐像素缓冲便于独立比较。
class Ssd1306Display {
public:
    std::array<uint8_t, 128 * 64> pixels{};
    void fill_rect(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t color)
    {
        for (int row = 0; row < h; ++row) {
            for (int col = 0; col < w; ++col) {
                const int px = x + col, py = y + row;
                if (px >= 0 && px < 128 && py >= 0 && py < 64) pixels[py * 128 + px] = color ? 1 : 0;
            }
        }
    }
    void draw_line(int16_t x0, int16_t y0, int16_t x1, int16_t y1, uint8_t color)
    {
        const int dx = std::abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
        const int dy = -std::abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
        int error = dx + dy;
        while (true) {
            fill_rect(x0, y0, 1, 1, color);
            if (x0 == x1 && y0 == y1) break;
            const int next = 2 * error;
            if (next >= dy) { error += dy; x0 += sx; }
            if (next <= dx) { error += dx; y0 += sy; }
        }
    }
};
extern Ssd1306Display g_display;
