#pragma once

void play_boot_animation();
void draw_connecting_screen();
void handle_touch();
bool should_force_config_mode();
void render_page();

// 应用终端或触摸选定的情绪；随心立即显示不同表情，固定情绪停止随机计时。
void set_current_mood(int mood);
// 主循环轮询随心计时；到期更新实际表情，不改变遥测中的随机模式。
void poll_random_mood();
