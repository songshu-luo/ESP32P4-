/*
 * 终端界面主骨架（S2-d）
 *
 *   S0：点屏 / 触摸 / 背光
 *   S1：以太网（网络卡片）
 *   S2-a：MQTT 接入（MQTT 服务器卡片）
 *   S2-b：泰山派真实指标大卡
 *   S2-c：在线状态灯（在线 / 离线 / 过期 / 未知）
 *   S2-d：顶部常驻状态栏 + 三个页面（总览 / 监控 / 设置）
 *   S2-e：多设备——状态灯变成「所有设备」的综合结论，总览页逐设备出卡
 *
 * 本文件只负责「跨页面」的东西：顶部状态栏、页签、定时器。
 * 各页面的内容在 ui_page_overview.c / ui_page_monitor.c（以及后续的设置页）里构建。
 *
 * 控制页已按需求移除：这块板子只做「查看状态」，不提供任何控制入口
 * （项目交接 §7 的红线也因此不受影响）。
 *
 * 设计原则：UI 线程只读各模块的互斥快照，绝不等待网络、绝不解析 JSON
 * （解析在 esp-mqtt 任务里做，见 device_metrics.c）。
 *
 * 中文字体：LVGL 自带的 Montserrat 只有拉丁字母，中文用 tools/gen_cjk_font.sh
 * 生成的子集字体（只包含 main/ 下出现过的汉字），尺寸 16/20/28 px。
 * 改动中文文案后必须重新生成字体，否则会显示成方块。
 */

#include "app_ui.h"
#include "app_ui_internal.h"
#include "app_params.h"

#include <stdio.h>
#include <string.h>

#include "esp_timer.h"

#include "app_settings.h"
#include "background.h"
#include "device_pending.h"
#include "device_registry.h"
#include "device_status.h"
#include "mqtt_link.h"

#include "fonts/cjk_fonts.h"

#include "bsp/esp-bsp.h"

/* UI 槽位数组按 UI_DEVICE_SLOTS 排布，必须与 registry 上限一致 */
_Static_assert(UI_DEVICE_SLOTS == DEVICE_REGISTRY_MAX_DEVICES,
               "UI_DEVICE_SLOTS 必须等于 DEVICE_REGISTRY_MAX_DEVICES");

#define APP_VERSION     "0.5.5-s2e"

/* 在线状态轮询周期（ms）：status 5 s 一条、有效期 15 s，500 ms 足够 */
#define STATUS_POLL_PERIOD_MS   (500)

typedef struct {
    const char *name;
    void (*build)(lv_obj_t *page);
} page_def_t;

app_ui_ctx_t s_ctx;

/* 监控页当前显示的设备槽位（◀ ▶ 按钮改它，监控页轮询回调读它）。
 * 初始 0：泰山派通常是最先上报的设备，开机就能看到它的详细数据。 */
int s_mon_slot = 0;

/* UI 定时器帧计数：每次 status_poll_cb（UI 定时器回调）自增一次。
 * OTA 自检任务会跨任务读取它，用 uint32 单调计数 + 无符号差值判断，
 * 这样回绕也不会误判；单个对齐 32 位读写在 P4 上是原子的，不需要锁。 */
static volatile uint32_t s_frame_count;

uint32_t app_ui_frame_count(void)
{
    return s_frame_count;
}

/* 页面顺序即页签顺序。
 * 控制页已按需求去掉——这块板子现在只负责「看」，不提供任何控制入口。
 * 设置页（S7）从占位页换成真实实现，页序保持 总览 / 监控 / 设置。 */
static const page_def_t PAGES[] = {
    { "总览", ui_page_overview_build },
    { "监控", ui_page_monitor_build },
    { "设置", ui_page_settings_build },
};

#define PAGE_COUNT  ((int)(sizeof(PAGES) / sizeof(PAGES[0])))

/* ---------------------------------------------------------------- 通用控件 */

/**
 * 字节数 → "1.7 / 3.8 GB"，避免在屏幕上出现 10 位数字。
 *
 * total <= 0（字段缺失）时返回 false，让调用方换成别的说明，
 * 而不是显示成 "0 / 0 MB"。
 */
bool ui_format_bytes_pair(char *buf, size_t len, double used, double total)
{
    const double gib = 1024.0 * 1024.0 * 1024.0;
    if (total <= 0) {
        return false;
    }
    if (total >= gib) {
        snprintf(buf, len, "%.1f / %.1f GB", used / gib, total / gib);
    } else {
        snprintf(buf, len, "%.0f / %.0f MB", used / (1024.0 * 1024.0),
                 total / (1024.0 * 1024.0));
    }
    return true;
}

/* ---------------------------------------------------------------- 玻璃卡片 */

/* 卡片登记表：滑动开始时统一把它们变实、滑动结束后统一淡回半透明。
 * 页面一次性建好，当前共 18 张（总览 6 + 监控 7 + 设置 5），24 留点余量。 */
#define UI_CARD_MAX (24)

static lv_obj_t *s_cards[UI_CARD_MAX];
static int s_card_cnt = 0;

/* 页面构建完成前不响应滚动事件：build_pages() 末尾的 set_active(0, OFF)
 * 也会同步走一遍 SCROLL_BEGIN/END，不拦住的话开机瞬间卡片会闪一下全实。 */
static bool s_cards_live = false;

/* 滚动结束后的「确认停稳」定时器：tabview 在 SCROLL_END 里还会启动
 * 吸附/惯性动画，而且 indev 发 SCROLL_END 时 scroll_obj 尚未清空，
 * lv_obj_is_scrolling() 当场看会一直是 true。这里等 40 ms 再看一次，
 * 真停了才淡回 PARAM_CARD_OPA，避免在吸附动画里做 alpha 混合。 */
static lv_timer_t *s_fade_tmr = NULL;

/* LVGL 9 的动画 exec 签名是 (void *, int32_t)，不能直接挂
 * lv_obj_set_style_bg_opa，这里包一层。 */
static void card_opa_anim_cb(void *var, int32_t value)
{
    lv_obj_set_style_bg_opa((lv_obj_t *)var, (lv_opa_t)value, 0);
}

/* 立即把所有卡片设成同一不透明度：滑动开始时用，瞬时设置比动画省事，
 * 也避免「手指已经在拖、卡片还在渐变」的混合开销。 */
static void cards_set_opa_instant(lv_opa_t opa)
{
    for (int i = 0; i < s_card_cnt; i++) {
        if (s_cards[i] == NULL) {
            continue;
        }
        /* 幂等：BEGIN / END 可能连续触发，先停掉这张卡上未完成的淡入动画。
         * 只删自己挂的 exec_cb，别误伤卡片上其它动画。 */
        lv_anim_delete(s_cards[i], card_opa_anim_cb);
        lv_obj_set_style_bg_opa(s_cards[i], opa, 0);
    }
}

/* 120 ms 内把卡片动画回半透明（滑动结束时用）。
 * 起点取卡片当前的不透明度而不是写死 255：tabview 吸附动画结束时
 * 会再发一次 SCROLL_END，那时卡片通常已经是 PARAM_CARD_OPA，若强行从 255 重新
 * 淡入会看到一次「突然变亮再暗下去」的闪烁。正常路径（BEGIN 刚把
 * 它设成 255）仍然是 255 → PARAM_CARD_OPA。 */
static void cards_fade_to(lv_opa_t opa)
{
    for (int i = 0; i < s_card_cnt; i++) {
        lv_obj_t *card = s_cards[i];
        if (card == NULL) {
            continue;
        }
        /* 幂等：SCROLL_END 可能连续触发，重复启动前先删掉旧动画 */
        lv_anim_delete(card, card_opa_anim_cb);

        const lv_opa_t cur = lv_obj_get_style_bg_opa(card, 0);
        if (cur == opa) {
            continue;
        }

        lv_anim_t a;
        lv_anim_init(&a);
        lv_anim_set_var(&a, card);
        lv_anim_set_values(&a, (int32_t)cur, (int32_t)opa);
        lv_anim_set_duration(&a, 120);
        lv_anim_set_exec_cb(&a, card_opa_anim_cb);
        lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
        lv_anim_start(&a);
    }
}

/* 40 ms 轮询一次：等滚动 / tabview 吸附动画真正停下，再把卡片淡回
 * 半透明。lv_obj_is_scrolling() 在 indev 刚发 SCROLL_END 的那一刻仍为
 * true（scroll_obj 还没清空），当场判断会把淡回永远挡掉。 */
static void fade_check_cb(lv_timer_t *timer)
{
    lv_obj_t *cont = (lv_obj_t *)lv_timer_get_user_data(timer);
    if (cont == NULL || lv_obj_is_scrolling(cont)) {
        return;     /* 还在动：保持不透明，下个周期再看 */
    }
    cards_fade_to(PARAM_CARD_OPA);
    lv_timer_pause(timer);
}

/**
 * 滑动开始：卡片变实（255）。
 *
 * 这两个事件是 tabview 的 content（真正滚动的对象）发出的，不是 tv；
 * 回调里用 lv_event_get_target(e) 现取事件对象，不缓存静态 tv，
 * 避免页面重建后回调还指着旧对象。
 */
static void pages_scroll_begin_cb(lv_event_t *e)
{
    if (!s_cards_live) {
        return;
    }
    lv_obj_t *scroll_obj = lv_event_get_target(e);
    if (scroll_obj == NULL) {
        return;
    }
    /* 新一轮滑动开始：先停掉上一轮的「停稳」检测 */
    if (s_fade_tmr != NULL) {
        lv_timer_pause(s_fade_tmr);
    }
    cards_set_opa_instant(LV_OPA_COVER);
}

/** 滑动结束：启动停稳检测，真停下后再用 120 ms 淡回 183（72%） */
static void pages_scroll_end_cb(lv_event_t *e)
{
    if (!s_cards_live) {
        return;
    }
    lv_obj_t *scroll_obj = lv_event_get_target(e);
    if (scroll_obj == NULL) {
        return;
    }
    if (s_fade_tmr != NULL) {
        lv_timer_reset(s_fade_tmr);
        lv_timer_resume(s_fade_tmr);
    } else {
        /* 理论上不会发生（定时器在 build_pages 里建好），兜底直接淡回 */
        cards_fade_to(PARAM_CARD_OPA);
    }
}

lv_obj_t *ui_card(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_remove_style_all(card);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, COLOR_CARD, 0);
    lv_obj_set_style_bg_opa(card, PARAM_CARD_OPA, 0);      /* 72% 半透明 */
    lv_obj_set_style_radius(card, 14, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, lv_color_white(), 0);
    lv_obj_set_style_border_opa(card, LV_OPA_10, 0);       /* 8%~10% 高光边 */
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_scrollable(card, false);

    if (s_card_cnt < UI_CARD_MAX) {
        s_cards[s_card_cnt++] = card;
    }
    return card;
}

lv_obj_t *ui_label(lv_obj_t *parent, const lv_font_t *font,
                   lv_color_t color, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, font, 0);
    lv_obj_set_style_text_color(label, color, 0);
    return label;
}

/* ---------------------------------------------------------------- 新设备确认弹窗 */

/* 弹窗对象（懒创建、复用）。卡片居中，语义与 OTA 遮罩一致：
 * 全屏半透明底吸收触摸，避免误触底下的页面控件。 */
static lv_obj_t *s_prompt_overlay = NULL;
static lv_obj_t *s_prompt_text = NULL;

/* 屏上正在显示的是哪个 pending 的 id：用于「从有到无」时判断要不要隐藏，
 * 也防止轮询每 500 ms 重复重绘同一句文案。 */
static char s_prompt_shown_id[DEVICE_REGISTRY_ID_LEN];

/** 弹窗按钮：允许 / 拒绝 */
static void prompt_allow_cb(lv_event_t *e)
{
    (void)e;
    /* 先隐藏再落盘：写 NVS 要几十毫秒，不能让按钮看起来「按了没反应」 */
    if (s_prompt_overlay != NULL) {
        lv_obj_set_hidden(s_prompt_overlay, true);
    }
    s_prompt_shown_id[0] = '\0';

    const esp_err_t err = device_pending_confirm();
    if (err != ESP_OK) {
        /* confirm 内部已回滚成 reject；这里只留日志，屏上不弹第二次 */
        ESP_LOGW("app_ui", "device confirm failed: %s", esp_err_to_name(err));
    }
}

static void prompt_deny_cb(lv_event_t *e)
{
    (void)e;
    if (s_prompt_overlay != NULL) {
        lv_obj_set_hidden(s_prompt_overlay, true);
    }
    s_prompt_shown_id[0] = '\0';
    device_pending_reject();
}

/**
 * 懒创建确认弹窗。
 *
 * 用 lv_layer_top() 而不是 scr：屏保（ui_screensaver）也在 top 层，但它只在
 * 息屏时显示；弹窗创建在它之后、每次 show 都 move_foreground，所以息屏-
 * 唤醒后仍然盖在最上面。遮罩只盖视觉，不动任何 lv_timer。
 */
static void prompt_create(void)
{
    lv_obj_t *layer = lv_layer_top();

    s_prompt_overlay = lv_obj_create(layer);
    lv_obj_remove_style_all(s_prompt_overlay);
    lv_obj_set_pos(s_prompt_overlay, 0, 0);
    lv_obj_set_size(s_prompt_overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_prompt_overlay, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_prompt_overlay, LV_OPA_60, 0);
    lv_obj_set_style_radius(s_prompt_overlay, 0, 0);
    lv_obj_set_style_border_width(s_prompt_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_prompt_overlay, 0, 0);
    lv_obj_set_scrollable(s_prompt_overlay, false);
    /* 吸收触摸：遮罩下面的页面控件一个都不能被误触 */
    lv_obj_add_flag(s_prompt_overlay, LV_OBJ_FLAG_CLICKABLE);

    /* 卡片不登记进 s_cards：那张表是给页面滚动时统一改不透明度的，
     * 弹窗是顶层对象，被 app_ui_build 删除后不能留下悬空指针。 */
    const int card_cnt_before = s_card_cnt;
    lv_obj_t *card = ui_card(s_prompt_overlay, 640, 260);
    s_card_cnt = card_cnt_before;
    lv_obj_center(card);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);

    lv_obj_t *title = ui_label(card, &lv_font_cjk_20, COLOR_WARN, "新设备接入");
    lv_obj_align(title, LV_ALIGN_TOP_LEFT, 0, 0);

    s_prompt_text = ui_label(card, &lv_font_cjk_20, COLOR_TEXT, "");
    lv_obj_set_pos(s_prompt_text, 0, 48);
    lv_obj_set_size(s_prompt_text, 608, 72);
    lv_label_set_long_mode(s_prompt_text, LV_LABEL_LONG_WRAP);

    lv_obj_t *hint = ui_label(card, &lv_font_cjk_16, COLOR_MUTED,
                              "60 秒内不操作将自动拒绝");
    lv_obj_align(hint, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    lv_obj_t *btn_deny = lv_button_create(card);
    lv_obj_align(btn_deny, LV_ALIGN_BOTTOM_RIGHT, -160, 0);
    lv_obj_set_size(btn_deny, 140, 48);
    lv_obj_set_style_radius(btn_deny, 10, 0);
    lv_obj_set_style_bg_color(btn_deny, COLOR_CARD, 0);
    lv_obj_set_style_border_width(btn_deny, 1, 0);
    lv_obj_set_style_border_color(btn_deny, COLOR_MUTED, 0);
    lv_obj_t *lbl_deny = ui_label(btn_deny, &lv_font_cjk_20, COLOR_TEXT, "拒绝");
    lv_obj_center(lbl_deny);
    lv_obj_set_clickable(lbl_deny, false);
    lv_obj_add_event_cb(btn_deny, prompt_deny_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *btn_allow = lv_button_create(card);
    lv_obj_align(btn_allow, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_size(btn_allow, 140, 48);
    lv_obj_set_style_radius(btn_allow, 10, 0);
    lv_obj_set_style_bg_color(btn_allow, COLOR_ACCENT, 0);
    lv_obj_t *lbl_allow = ui_label(btn_allow, &lv_font_cjk_20, COLOR_BG, "允许");
    lv_obj_center(lbl_allow);
    lv_obj_set_clickable(lbl_allow, false);
    lv_obj_add_event_cb(btn_allow, prompt_allow_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_set_hidden(s_prompt_overlay, true);
}

void app_ui_device_prompt_show(const char *id, const char *type_str)
{
    if (id == NULL || id[0] == '\0') {
        return;
    }
    if (!bsp_display_lock(0)) {
        return;
    }

    if (s_prompt_overlay == NULL) {
        prompt_create();
    }
    if (s_prompt_overlay == NULL || s_prompt_text == NULL) {
        bsp_display_unlock();
        return;
    }

    /* 同一台设备已经在屏上：不重绘，避免每 500 ms 闪一下 */
    if (strcmp(s_prompt_shown_id, id) != 0 ||
        lv_obj_is_hidden(s_prompt_overlay)) {
        const char *type_cn = (type_str != NULL && strcmp(type_str, "linux") == 0)
                                  ? "linux" : "windows";
        lv_label_set_text_fmt(s_prompt_text, "新增 %s（%s），允许接入？",
                              id, type_cn);
        snprintf(s_prompt_shown_id, sizeof(s_prompt_shown_id), "%s", id);
    }

    lv_obj_set_hidden(s_prompt_overlay, false);
    lv_obj_move_foreground(s_prompt_overlay);

    bsp_display_unlock();
}

void app_ui_device_prompt_hide(void)
{
    if (!bsp_display_lock(0)) {
        return;
    }
    if (s_prompt_overlay != NULL) {
        lv_obj_set_hidden(s_prompt_overlay, true);
    }
    s_prompt_shown_id[0] = '\0';
    bsp_display_unlock();
}

/* ---------------------------------------------------------------- OTA 视觉冻结遮罩 */

/* 业务页面容器句柄（tabview）。OTA 期间只给它加 HIDDEN 做视觉冻结，
 * 不暂停定时器、不删除控件；end 时原样清掉标志。 */
static lv_obj_t *s_pages_tv = NULL;

/* 遮罩懒创建：首次 begin 时建好，之后复用，避免每次升级都重建控件 */
/* app_ui_build() 传进来的 display，begin 时用它取活动屏幕
 * （避免 lv_display_get_screen_active(NULL) 的弃用路径） */
static lv_display_t *s_disp = NULL;

static lv_obj_t *s_ota_overlay = NULL;
static lv_obj_t *s_ota_bar = NULL;
static lv_obj_t *s_ota_pct = NULL;

/* progress 节流状态：百分比变化 ≥5 或距上次刷新 ≥1000 ms 才更新 */
static int      s_ota_last_pct = -1;
static uint32_t s_ota_last_ms  = 0;

/**
 * 懒创建全屏遮罩：深色不透明底 + 标题 / 副标题 + 进度条 + 百分比。
 *
 * 只盖一层视觉，不碰任何 lv_timer。遮罩是 scr 的最后一个子对象并
 * move_foreground()，确保盖在状态栏和页面之上。
 */
static void ota_overlay_create(lv_obj_t *scr)
{
    s_ota_overlay = lv_obj_create(scr);
    lv_obj_remove_style_all(s_ota_overlay);
    lv_obj_set_pos(s_ota_overlay, 0, 0);
    lv_obj_set_size(s_ota_overlay, lv_pct(100), lv_pct(100));
    lv_obj_set_style_bg_color(s_ota_overlay, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(s_ota_overlay, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(s_ota_overlay, 0, 0);
    lv_obj_set_style_border_width(s_ota_overlay, 0, 0);
    lv_obj_set_style_pad_all(s_ota_overlay, 0, 0);
    lv_obj_set_scrollable(s_ota_overlay, false);
    /* 视觉冻结：遮罩吸收触摸，避免误触底下的页面控件 */
    lv_obj_add_flag(s_ota_overlay, LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *title = ui_label(s_ota_overlay, &lv_font_cjk_28, COLOR_TEXT,
                               "正在升级固件");
    lv_obj_align(title, LV_ALIGN_CENTER, 0, -70);

    lv_obj_t *sub = ui_label(s_ota_overlay, &lv_font_cjk_20, COLOR_WARN,
                             "请勿断电");
    lv_obj_align(sub, LV_ALIGN_CENTER, 0, -10);

    s_ota_bar = lv_bar_create(s_ota_overlay);
    lv_obj_set_size(s_ota_bar, 520, 16);
    lv_obj_align(s_ota_bar, LV_ALIGN_CENTER, 0, 60);
    lv_bar_set_range(s_ota_bar, 0, 100);
    lv_bar_set_value(s_ota_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_ota_bar, COLOR_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_ota_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ota_bar, COLOR_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_ota_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    s_ota_pct = ui_label(s_ota_overlay, &lv_font_cjk_20, COLOR_TEXT, "0%");
    lv_obj_align(s_ota_pct, LV_ALIGN_CENTER, 0, 100);

    lv_obj_add_flag(s_ota_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_ota_overlay);
}

void app_ui_ota_overlay_begin(void)
{
    if (!bsp_display_lock(0)) {
        return;
    }

    lv_obj_t *scr = lv_display_get_screen_active(s_disp);
    if (scr == NULL) {
        bsp_display_unlock();
        return;
    }

    if (s_ota_overlay == NULL) {
        ota_overlay_create(scr);
    }

    /* 隐藏业务页面：只加 HIDDEN 标志，容器本身和定时器都原样保留 */
    if (s_pages_tv != NULL) {
        lv_obj_add_flag(s_pages_tv, LV_OBJ_FLAG_HIDDEN);
    }

    s_ota_last_pct = -1;
    s_ota_last_ms  = 0;
    lv_bar_set_value(s_ota_bar, 0, LV_ANIM_OFF);
    lv_label_set_text(s_ota_pct, "0%");

    lv_obj_clear_flag(s_ota_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_ota_overlay);

    bsp_display_unlock();

    /* OTA 期间熄屏：写 flash 会关 cache，PSRAM 帧缓冲取不到数据，面板必然异色闪烁，
     * 物理上无法避免，熄屏是唯一体面的处理；亮度值不写回 NVS，重启后自然恢复。 */
    bsp_display_brightness_set(0);
}

void app_ui_ota_overlay_progress(int percent)
{
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }

    if (!bsp_display_lock(0)) {
        return;
    }

    if (s_ota_overlay == NULL || s_ota_bar == NULL || s_ota_pct == NULL) {
        bsp_display_unlock();
        return;
    }

    /* 节流：变化 ≥5% 或距上次刷新 ≥1000 ms 才重绘，降低下载期间刷新开销 */
    const uint32_t now = lv_tick_get();
    const bool pct_changed = (s_ota_last_pct < 0) ||
                             (percent - s_ota_last_pct >= 5) ||
                             (s_ota_last_pct - percent >= 5);
    const bool time_elapsed = (s_ota_last_ms == 0) ||
                              ((uint32_t)(now - s_ota_last_ms) >= 1000u);
    if (!pct_changed && !time_elapsed) {
        bsp_display_unlock();
        return;
    }

    s_ota_last_pct = percent;
    s_ota_last_ms  = now;

    lv_bar_set_value(s_ota_bar, percent, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_ota_pct, "%d%%", percent);

    bsp_display_unlock();
}

void app_ui_ota_overlay_end(void)
{
    if (!bsp_display_lock(0)) {
        return;
    }

    if (s_pages_tv != NULL) {
        lv_obj_remove_flag(s_pages_tv, LV_OBJ_FLAG_HIDDEN);
    }
    if (s_ota_overlay != NULL) {
        lv_obj_add_flag(s_ota_overlay, LV_OBJ_FLAG_HIDDEN);
    }

    s_ota_last_pct = -1;
    s_ota_last_ms  = 0;

    bsp_display_unlock();

    bsp_display_brightness_set(app_settings_get_brightness());
}

/* ---------------------------------------------------------------- 顶部状态栏 */

/**
 * 常驻在三个页面之上的一行：
 *
 *   ● 在线   总览                          固件 0.5.4-s2e
 *
 * 状态灯从 S2-c 的指标区挪到这里——它描述的是「链路和设备」，不属于某一页。
 * clock_synced=false 时中间会出现一行黄色提示（协议 §4.1 要求）。
 */
static void build_status_bar(lv_obj_t *scr)
{
    lv_obj_t *bar = lv_obj_create(scr);
    lv_obj_remove_style_all(bar);
    lv_obj_set_pos(bar, 0, 0);
    lv_obj_set_size(bar, lv_pct(100), STATUS_BAR_H);
    lv_obj_set_style_bg_color(bar, COLOR_BAR, 0);
    /* 80% 半透明：状态栏不在 content 内，滑动时不重绘，可以长期半透明 */
    lv_obj_set_style_bg_opa(bar, PARAM_BAR_OPA, 0);
    lv_obj_set_scrollable(bar, false);

    s_ctx.lamp = lv_obj_create(bar);
    lv_obj_remove_style_all(s_ctx.lamp);
    lv_obj_set_size(s_ctx.lamp, 16, 16);
    lv_obj_set_style_radius(s_ctx.lamp, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ctx.lamp, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ctx.lamp, COLOR_MUTED, 0);
    lv_obj_set_clickable(s_ctx.lamp, false);
    lv_obj_set_pos(s_ctx.lamp, 24, 20);

    s_ctx.lbl_status = ui_label(bar, &lv_font_cjk_20, COLOR_MUTED, "未知");
    lv_obj_set_pos(s_ctx.lbl_status, 48, 14);

    /* 这里只显示当前页面名；设备名在总览页的卡片和监控页页头里 */
    s_ctx.lbl_page = ui_label(bar, &lv_font_cjk_20, COLOR_ACCENT, PAGES[0].name);
    lv_obj_set_pos(s_ctx.lbl_page, 132, 14);

    s_ctx.lbl_clock_warn = ui_label(bar, &lv_font_cjk_16, COLOR_WARN,
                                    "有设备时间未同步，过期判断不可信");
    lv_obj_set_pos(s_ctx.lbl_clock_warn, 216, 18);
    lv_obj_add_flag(s_ctx.lbl_clock_warn, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *ver = ui_label(bar, &lv_font_cjk_16, COLOR_MUTED, "固件 " APP_VERSION);
    lv_obj_align(ver, LV_ALIGN_RIGHT_MID, -24, 0);
}

/* ---------------------------------------------------------------- 页签 */

/** 页签被点中 / 被滑动切换时，更新状态栏里的页面名 */
static void tab_changed_cb(lv_event_t *e)
{
    lv_obj_t *tv = lv_event_get_target(e);
    const uint32_t idx = lv_tabview_get_tab_active(tv);
    if (idx < (uint32_t)PAGE_COUNT) {
        lv_label_set_text(s_ctx.lbl_page, PAGES[idx].name);
    }
}

/**
 * 三个页面用 lv_tabview：它自带「按钮 + 左右滑动」两种切换方式，
 * 不需要自己实现手势识别，也不会把触摸事件和页面内控件抢走。
 */
static void build_pages(lv_obj_t *scr)
{
    lv_obj_t *tv = lv_tabview_create(scr);
    /* 记住页面容器句柄：OTA 遮罩只对这里加/清 HIDDEN，不重构页面结构 */
    s_pages_tv = tv;
    lv_obj_set_pos(tv, 0, STATUS_BAR_H);
    lv_obj_set_size(tv, lv_pct(100), LV_VER_RES - STATUS_BAR_H);
    lv_tabview_set_tab_bar_position(tv, LV_DIR_TOP);
    /* tab_pos 是 LV_DIR_TOP（属于 LV_DIR_VER），所以这里设的是高度 */
    lv_tabview_set_tab_bar_size(tv, TAB_BAR_H);
    /* tv 本身透明：背景图在最底层，tv 不能盖一层不透明底 */
    lv_obj_set_style_bg_opa(tv, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(tv, 0, 0);
    lv_obj_add_event_cb(tv, tab_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* 页签栏：只覆盖主题的视觉样式（背景/圆角/内边距），**不能** remove_style_all——
     * flex_flow 在 LVGL 9 里也是样式属性，全删后三个页签按钮会全部叠在原点，
     * 屏幕上就是一团叠字。尺寸 100% x 56。 */
    lv_obj_t *tab_bar = lv_tabview_get_tab_bar(tv);
    lv_obj_set_size(tab_bar, lv_pct(100), TAB_BAR_H);
    lv_obj_set_style_bg_color(tab_bar, COLOR_BAR, 0);
    lv_obj_set_style_bg_opa(tab_bar, PARAM_BAR_OPA, 0);
    lv_obj_set_style_radius(tab_bar, 0, 0);
    lv_obj_set_style_border_width(tab_bar, 0, 0);
    lv_obj_set_style_shadow_width(tab_bar, 0, 0);
    lv_obj_set_style_pad_all(tab_bar, 0, 0);
    lv_obj_set_style_pad_column(tab_bar, 0, 0);

    /* 内容容器：不留内边距和间距，页面自己按 1024x(600-56-56) 排版；
     * 透明才能让背景图透上来（页面本身已经 remove_style_all）。 */
    lv_obj_t *cont = lv_tabview_get_content(tv);
    lv_obj_set_style_bg_opa(cont, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(cont, 0, 0);
    lv_obj_set_style_pad_row(cont, 0, 0);
    lv_obj_set_style_pad_column(cont, 0, 0);

    /* 真正被拖动 / 惯性滚动的是 content，不是 tv：LVGL 9 的 tabview 把
     * SCROLL_BEGIN / SCROLL_END 发给 content（tv 默认不冒泡事件），所以
     * 两个回调挂在 content 上；回调里仍用 lv_event_get_target(e) 现取对象。 */
    lv_obj_add_event_cb(cont, pages_scroll_begin_cb, LV_EVENT_SCROLL_BEGIN, NULL);
    lv_obj_add_event_cb(cont, pages_scroll_end_cb, LV_EVENT_SCROLL_END, NULL);

    /* 停稳检测定时器：默认暂停，SCROLL_END 之后才启动 */
    s_fade_tmr = lv_timer_create(fade_check_cb, 40, cont);
    if (s_fade_tmr != NULL) {
        lv_timer_pause(s_fade_tmr);
    }

    for (int i = 0; i < PAGE_COUNT; i++) {
        lv_obj_t *page = lv_tabview_add_tab(tv, PAGES[i].name);

        /* 页面默认样式是白底 + 圆角 + 内边距，全部去掉，由页面自己排版。
         * 注意：remove_style_all 会连 add_tab 里 set_size(100%,100%) 的本地样式
         * 一起删掉，页面会缩回默认尺寸导致卡片被裁剪/叠在一起——删完必须补回去。 */
        lv_obj_remove_style_all(page);
        lv_obj_set_size(page, lv_pct(100), lv_pct(100));
        lv_obj_set_style_pad_all(page, 0, 0);
        lv_obj_set_scrollable(page, false);

        /* 页签按钮的文字必须换成中文字体，否则默认 montserrat 显示成方块 */
        lv_obj_t *btn = lv_tabview_get_tab_button(tv, i);
        if (btn != NULL) {
            lv_obj_set_style_radius(btn, 0, 0);
            lv_obj_set_style_border_width(btn, 0, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            lv_obj_set_style_text_font(btn, &lv_font_cjk_20, 0);
            lv_obj_set_style_text_color(btn, COLOR_MUTED, 0);
            lv_obj_set_style_text_color(btn, COLOR_ACCENT, LV_STATE_CHECKED);
            lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
            /* 选中态：60% 而非全不透明，背景图能透上来一点 */
            lv_obj_set_style_bg_opa(btn, LV_OPA_60, LV_STATE_CHECKED);
            lv_obj_set_style_bg_color(btn, COLOR_CARD, LV_STATE_CHECKED);
        }

        if (PAGES[i].build != NULL) {
            PAGES[i].build(page);
        }
    }

    /* 先默认选中「总览」；每个页面要么有真实构建函数，要么是占位页 */
    lv_tabview_set_active(tv, 0, LV_ANIM_OFF);
}

/**
 * 从总览页的设备卡跳到监控页并选中该槽位。
 *
 * 调用方（卡片点击回调）只在本页内做手势判定；这里再做一次设备状态校验，
 * 防止「卡片显示时可点、点下去那一刻设备已被删/仍在待确认」的竞态。
 * 先刷新再切页：切换动画期间监控页显示的数据已经是目标设备的。
 */
void app_ui_open_monitor(int slot)
{
    if (slot < 0 || slot >= DEVICE_REGISTRY_MAX_DEVICES) {
        return;
    }
    if (s_pages_tv == NULL) {
        return;
    }

    device_registry_entry_t entry;
    device_registry_get(slot, &entry);
    if (entry.id[0] == '\0' || entry.reg_state != DEVICE_REG_STATE_ACTIVE) {
        return;
    }

    s_mon_slot = slot;
    ui_page_monitor_refresh();
    lv_tabview_set_active(s_pages_tv, 1, LV_ANIM_ON);
}

/* ---------------------------------------------------------------- 在线状态灯 */

/**
 * 三态判定，严格按 protocol/topics-v1.md §3 的优先级。
 * S2-e 起不再只看一台设备，而是把所有已接入设备汇总成一个结论：
 *
 *   1. Hub 不可达（MQTT 没连上）      → 未知，绝不沿用上次的绿色
 *   2. 一台设备都没接入                → 等待设备
 *   3. 有任何一台报 offline（LWT）      → N 台离线（红）
 *   4. 所有设备都 online 且没过期       → 在线（绿）
 *   5. 有设备心跳超时                  → N 台过期（黄）
 *   6. 其余（收到过但状态不认识）       → 未知
 *
 * 第 1 条是重点：broker 挂了以后，最后一条 retained 的 online 还躺在那里，
 * 只看消息的话灯会一直绿着——这正是要避免的「假在线」。
 * 「全部在线才绿」也是同一个道理：有一台断了就不该给人「都没事」的印象。
 */
static void status_poll_cb(lv_timer_t *timer)
{
    (void)timer;

    /* UI 帧计数：OTA 自检用它判断 UI 定时器在 120 秒窗口内是否还在跑 */
    s_frame_count++;

    mqtt_link_status_t link;
    mqtt_link_get_status(&link);

    /* M1：槽位表可能有空洞（DELETE 过），只统计 id 非空的槽；
     * 也不把 pending（还没确认、没有帧）的设备算进「未知」，否则屏上会
     * 在等待确认期间显示「N 台过期」。 */
    int count = 0;
    int online = 0;
    int offline = 0;
    int expired = 0;
    int unknown = 0;
    bool clock_untrusted = false;

    for (int slot = 0; slot < DEVICE_REGISTRY_MAX_DEVICES; slot++) {
        device_registry_entry_t entry;
        device_registry_get(slot, &entry);
        if (entry.id[0] == '\0' || entry.reg_state == DEVICE_REG_STATE_PENDING) {
            continue;
        }
        count++;

        device_status_t s;
        device_status_get(slot, &s);
        if (!s.ever_received) {
            unknown++;
            continue;
        }
        switch (s.state) {
        case DEVICE_STATUS_ONLINE:  online++;  break;
        case DEVICE_STATUS_OFFLINE: offline++; break;
        default:                    expired++; break;   /* 收到过但已超时 */
        }
        if (s.has_clock_flag && !s.clock_synced) {
            clock_untrusted = true;
        }
    }

    const char *text;
    lv_color_t  color;

    if (link.state != MQTT_LINK_ONLINE) {
        text  = "未知";
        color = COLOR_MUTED;
    } else if (count == 0 || (count - unknown) == 0) {
        text  = "等待设备";
        color = COLOR_MUTED;
    } else if (offline > 0) {
        text  = NULL;   /* 下面按数量格式化 */
        color = COLOR_ERR;
    } else if (online == count - unknown) {
        text  = "在线";
        color = COLOR_OK;
    } else if (expired > 0) {
        text  = NULL;
        color = COLOR_WARN;
    } else {
        text  = "未知";
        color = COLOR_MUTED;
    }

    lv_obj_set_style_bg_color(s_ctx.lamp, color, 0);
    if (text != NULL) {
        lv_label_set_text(s_ctx.lbl_status, text);
    } else if (offline > 0) {
        lv_label_set_text_fmt(s_ctx.lbl_status, "%d 台离线", offline);
    } else {
        lv_label_set_text_fmt(s_ctx.lbl_status, "%d 台过期", expired);
    }
    lv_obj_set_style_text_color(s_ctx.lbl_status, color, 0);

    /* 协议 §4.1：设备报 clock_synced=false 时订阅方必须提示时间不可信。
     * 只在链路通、且确实有设备报了该字段为 false 时才提示——链路断开时
     * 「时间未同步」会让状态栏同时出现两个警告，反而看不出重点。 */
    if (link.state == MQTT_LINK_ONLINE && clock_untrusted) {
        lv_obj_remove_flag(s_ctx.lbl_clock_warn, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_add_flag(s_ctx.lbl_clock_warn, LV_OBJ_FLAG_HIDDEN);
    }

    /* M1：新设备待确认流程的驱动（D11）。
     *
     * 两件事都在 UI 定时器里做：
     *   1. 超时判定：device_pending_tick() 到点会 reject 并释放槽位；
     *   2. 弹窗跟随 pending 状态：从无到有 → show，从有到无 → hide。
     * 时间基准是 esp_timer（不是 lv_tick），所以 OTA/日志卡顿不会延长 60 s。 */
    const int64_t now_ms = esp_timer_get_time() / 1000;
    (void)device_pending_tick(now_ms);

    const int pending_slot = device_pending_slot();
    if (pending_slot >= 0) {
        char id[DEVICE_REGISTRY_ID_LEN];
        char type_str[16];
        if (device_pending_get(id, sizeof(id), type_str, sizeof(type_str))) {
            /* 息屏时弹窗只有 3% 背光，现场根本看不见，60 秒一到就自动拒绝。
             * 有待确认设备先把屏点亮（幂等）；这不是新增交互，只是让
             * 「必须在屏上点一下」这件事真的可做。 */
            if (app_settings_is_dimmed()) {
                app_settings_wake_now();
            }
            app_ui_device_prompt_show(id, type_str);
        }
    } else if (s_prompt_shown_id[0] != '\0') {
        app_ui_device_prompt_hide();
    }

    /* 息屏 / 唤醒统一在这里驱动：LVGL 定时器已经在跑，不需要再建一个。
     * 这一步只读「无操作时长」，不碰任何跨任务共享状态。 */
    app_settings_tick();
}

/* ---------------------------------------------------------------- 背景层 */

/* 全屏背景层句柄。app_ui_build() 时 background_dsc() 通常还是 NULL
 * （UI 在 wall_sd_init() 之前就建好了，SD 还没挂载），所以先留着句柄，
 * 等 main.c 解码完成后用 app_ui_background_refresh() 补挂图。 */
static lv_obj_t *s_bg_obj = NULL;

/**
 * 全屏背景图（/sdcard/bg.jpg 解码后由 background_dsc() 提供）。
 *
 * 它是 scr 的第一个子对象，再 move_background() 一次保证压在最底：
 * 状态栏、tabview、页签栏都盖在它上面，滑动页面时只有 content 动，
 * 这一层完全静止，不会被重复贴图。
 *
 * 没有图（没插卡 / 没 bg.jpg / 解码失败）时不设源，靠 bg_color + COVER
 * 兜底成和改造前一样的纯色底。lv_image 本身不接收点击、不滚动，
 * 不会干扰页面手势。
 */
static void build_background(lv_obj_t *scr)
{
    lv_obj_t *bg_obj = lv_image_create(scr);
    lv_obj_set_size(bg_obj, 1024, 600);
    lv_obj_align(bg_obj, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_color(bg_obj, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(bg_obj, LV_OPA_COVER, 0);
    lv_obj_set_clickable(bg_obj, false);
    lv_obj_set_scrollable(bg_obj, false);

    const lv_image_dsc_t *bg = background_dsc();
    if (bg != NULL) {
        lv_image_set_src(bg_obj, bg);
    }

    lv_obj_move_background(bg_obj);
    s_bg_obj = bg_obj;
}

void app_ui_background_refresh(void)
{
    if (s_bg_obj == NULL) {
        return;
    }
    const lv_image_dsc_t *bg = background_dsc();
    if (bg == NULL) {
        /* 没图：保持纯色底，什么也不做 */
        return;
    }
    lv_image_set_src(s_bg_obj, bg);
    /* 设源会重算尺寸/重绘，再压回最底一次，防止以后有人插对象进来 */
    lv_obj_move_background(s_bg_obj);
}

/* ---------------------------------------------------------------- 界面构建 */

void app_ui_build(lv_display_t *disp)
{
    s_disp = disp;
    lv_obj_t *scr = lv_display_get_screen_active(disp);
    /* 旧界面（含 content）马上要被清掉，先把引用它的停稳定时器删掉 */
    if (s_fade_tmr != NULL) {
        lv_timer_delete(s_fade_tmr);
        s_fade_tmr = NULL;
    }
    lv_obj_clean(scr);
    /* lv_obj_clean 已删掉旧卡片，登记表里的指针全部失效；重新构建时清零 */
    s_card_cnt = 0;
    s_cards_live = false;
    /* 旧页面容器和遮罩也已被 lv_obj_clean 删除，句柄一并清空（下次 begin 重建遮罩） */
    s_pages_tv = NULL;
    s_ota_overlay = NULL;
    s_ota_bar = NULL;
    s_ota_pct = NULL;
    /* 弹窗建在 lv_layer_top() 上，lv_obj_clean(scr) 不会删它，必须手动删 */
    if (s_prompt_overlay != NULL) {
        lv_obj_delete(s_prompt_overlay);
    }
    s_prompt_overlay = NULL;
    s_prompt_text = NULL;
    s_prompt_shown_id[0] = '\0';
    s_ota_last_pct = -1;
    s_ota_last_ms = 0;
    lv_obj_set_style_bg_color(scr, COLOR_BG, 0);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 背景层必须最先建、并且压在最底，后面的状态栏和 tabview 都盖在它上面 */
    build_background(scr);

    build_status_bar(scr);
    build_pages(scr);

    /* 页面（以及卡片登记表）到这里才是完整可用的，之后才允许滚动回调改不透明度；
     * 否则 build_pages 末尾的 set_active(0, OFF) 会让卡片先闪一下全实再淡回。 */
    s_cards_live = true;

    lv_timer_create(status_poll_cb, STATUS_POLL_PERIOD_MS, NULL);

    /* 首帧就把真实状态填上，避免开机先闪一下占位文字 */
    status_poll_cb(NULL);
}
