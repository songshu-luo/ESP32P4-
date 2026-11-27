/*
 * 编译期参数默认值（进 git，作为唯一默认来源）
 *
 * 实际生效的参数在 main/app_params.h —— 该文件由 Esp32Studio 生成、
 * 已加入 .gitignore。app_params.h 缺失时 CMake 会自动从本文件复制一份，
 * 所以空仓库 clone 下来仍然可以直接编译。
 *
 * 改默认值请改本文件；改实际参数请在 APP 里改，不要手改 app_params.h。
 */
#pragma once

/* 显示：亮度百分比 10..100 */
#define PARAM_DEFAULT_BRIGHTNESS   (80)
#define PARAM_DIM_BRIGHTNESS       (30)

/* 息屏：无操作超时（毫秒）；0 = 常亮 */
#define PARAM_DIM_TIMEOUT_MS       (300000)

/* 休眠壁纸自动轮播间隔（毫秒）；0 = 不轮播 */
#define PARAM_SLEEP_ROTATE_MS      (180000)

/* 休眠壁纸交叉淡入时长（毫秒） */
#define PARAM_FADE_MS              (300)

/* 外观：LVGL 不透明度 0..255（183 = 72%，204 = 80%） */
#define PARAM_CARD_OPA             (183)
#define PARAM_BAR_OPA              (204)
