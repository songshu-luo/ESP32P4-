/*
 * S0 基线自检界面：点屏 / 触摸 / 背光 三项独立可见验证
 */
#pragma once

#include <stdint.h>

#include "lvgl.h"

/** 在指定屏幕上构建自检界面。调用前必须已持有 LVGL 锁。 */
void app_ui_build(lv_display_t *disp);

/**
 * @brief UI 定时器帧计数（uint32 单调递增，回绕无妨）
 *
 * 每次 status_poll_cb（500 ms）自增。OTA 自检任务在 120 秒窗口内每 2 秒
 * 采样一次，用无符号差值判断 UI 定时器是否仍在运转。
 */
uint32_t app_ui_frame_count(void);

/** 从总览页跳到监控页并选中指定槽位。调用前必须已持有 LVGL 锁。 */
void app_ui_open_monitor(int slot);

/**
 * 背景图解码完成（background_init）之后调用一次：把图挂到 app_ui_build()
 * 已建好的全屏背景层上。SD 挂载在 UI 建好之后才完成，所以需要这一次补挂。
 * 没有背景图时什么也不做（保持纯色底）。调用前必须已持有 LVGL 锁。
 */
void app_ui_background_refresh(void);

/*
 * 新设备确认弹窗（M1）
 *
 * [允许]/[拒绝] 由弹窗自己的按钮回调驱动：允许 → device_pending_confirm()
 * 并落盘，拒绝 → device_pending_reject() 并释放槽位。两个函数都自行加/解
 * LVGL 锁，可以在任意任务里调用（app_ui_device_prompt_show 由 UI 定时器调）。
 */
void app_ui_device_prompt_show(const char *id, const char *type_str);
void app_ui_device_prompt_hide(void);

/*
 * OTA 期间视觉冻结遮罩（升级进度）
 *
 * 只做「视觉覆盖」，不暂停、不删除任何 lv_timer：status_poll_cb 的帧计数
 * 是 OTA 自检四条判据之一，定时器必须照常跑。遮罩本身懒创建，首次 begin
 * 时建好，之后复用。三个函数内部自行加/解 LVGL 锁，调用方无需持锁。
 *
 * begin 会关闭背光（OTA 写 flash 期间 cache 关闭，PSRAM 帧缓冲断供，面板
 * 必然异色闪烁，熄屏规避），end 会按设置恢复亮度。
 */
void app_ui_ota_overlay_begin(void);
void app_ui_ota_overlay_progress(int percent);
void app_ui_ota_overlay_end(void);
