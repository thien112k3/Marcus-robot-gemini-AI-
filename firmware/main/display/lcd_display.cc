#include "lcd_display.h"
#include "assets/lang_config.h"
#include "gif/lvgl_gif.h"
#include "lvgl_theme.h"
#include "settings.h"

#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_lvgl_port.h>
#include <esp_psram.h>
#include <material_symbols.h>
#include <noto_emoji.h>
#include <src/misc/cache/lv_cache.h>
#include <algorithm>
#include <cstring>
#include <vector>

#include "board.h"

#define TAG "LcdDisplay"

LV_FONT_DECLARE(BUILTIN_TEXT_FONT);
LV_FONT_DECLARE(BUILTIN_ICON_FONT);
LV_FONT_DECLARE(font_material_symbols_30_4);
LV_FONT_DECLARE(font_noto_emoji_30_4);

void LcdDisplay::InitializeLcdThemes() {
    auto text_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_TEXT_FONT);
    auto icon_font = std::make_shared<LvglBuiltInFont>(&BUILTIN_ICON_FONT);
    auto large_icon_font = std::make_shared<LvglBuiltInFont>(&font_material_symbols_30_4);
    auto emoji_font = std::make_shared<LvglBuiltInFont>(&font_noto_emoji_30_4);

    // light theme
    auto light_theme = new LvglTheme("light");
    light_theme->set_background_color(lv_color_hex(0xFFFFFF));
    light_theme->set_text_color(lv_color_hex(0x000000));
    light_theme->set_chat_background_color(lv_color_hex(0xE0E0E0));
    light_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    light_theme->set_assistant_bubble_color(lv_color_hex(0xDDDDDD));
    light_theme->set_system_bubble_color(lv_color_hex(0xFFFFFF));
    light_theme->set_system_text_color(lv_color_hex(0x000000));
    light_theme->set_border_color(lv_color_hex(0x000000));
    light_theme->set_low_battery_color(lv_color_hex(0x000000));
    light_theme->set_text_font(text_font);
    light_theme->set_icon_font(icon_font);
    light_theme->set_large_icon_font(large_icon_font);
    light_theme->set_emoji_font(emoji_font);

    // dark theme
    auto dark_theme = new LvglTheme("dark");
    dark_theme->set_background_color(lv_color_hex(0x000000));
    dark_theme->set_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_chat_background_color(lv_color_hex(0x1F1F1F));
    dark_theme->set_user_bubble_color(lv_color_hex(0x00FF00));
    dark_theme->set_assistant_bubble_color(lv_color_hex(0x222222));
    dark_theme->set_system_bubble_color(lv_color_hex(0x000000));
    dark_theme->set_system_text_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_border_color(lv_color_hex(0xFFFFFF));
    dark_theme->set_low_battery_color(lv_color_hex(0xFF0000));
    dark_theme->set_text_font(text_font);
    dark_theme->set_icon_font(icon_font);
    dark_theme->set_large_icon_font(large_icon_font);
    dark_theme->set_emoji_font(emoji_font);

    auto& theme_manager = LvglThemeManager::GetInstance();
    theme_manager.RegisterTheme("light", light_theme);
    theme_manager.RegisterTheme("dark", dark_theme);
}

LcdDisplay::LcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                       int height)
    : panel_io_(panel_io), panel_(panel) {
    width_ = width;
    height_ = height;

    // Initialize LCD themes
    InitializeLcdThemes();

    // Load theme from settings (default dark for pure black background)
    Settings settings("display", false);
    std::string theme_name = settings.GetString("theme", "dark");
    current_theme_ = LvglThemeManager::GetInstance().GetTheme(theme_name);

    // Create a timer to hide the preview image
    esp_timer_create_args_t preview_timer_args = {
        .callback =
            [](void* arg) {
                LcdDisplay* display = static_cast<LcdDisplay*>(arg);
                display->SetPreviewImage(nullptr);
            },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "preview_timer",
        .skip_unhandled_events = false,
    };
    esp_timer_create(&preview_timer_args, &preview_timer_);
}

SpiLcdDisplay::SpiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                             int width, int height, int offset_x, int offset_y, bool mirror_x,
                             bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    // draw black
    std::vector<uint16_t> buffer(width_, 0x0000);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    // Set the display to on
    ESP_LOGI(TAG, "Turning display on");
    {
        esp_err_t __err = esp_lcd_panel_disp_on_off(panel_, true);
        if (__err == ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "Panel does not support disp_on_off; assuming ON");
        } else {
            ESP_ERROR_CHECK(__err);
        }
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

#if CONFIG_SPIRAM
    // lv image cache, currently only PNG is supported
    size_t psram_size_mb = esp_psram_get_size() / 1024 / 1024;
    if (psram_size_mb >= 8) {
#if CONFIG_LV_USE_BUILTIN_MALLOC
        // Base TLSF pool is CONFIG_LV_MEM_SIZE_KILOBYTES in PSRAM; grow it so
        // the 2MB decoded-image cache does not exhaust a 2MB-PSRAM-safe pool.
        // TLSF rejects any single pool larger than LV_MEM_SIZE when
        // LV_MEM_POOL_EXPAND_SIZE is 0 (block_size_max = 1 << ceil(log2(LV_MEM_SIZE))).
        const size_t extra_total = 2560 * 1024;
        const size_t chunk_size = LV_MEM_SIZE;
        size_t added = 0;
        while (added < extra_total) {
            size_t this_chunk = extra_total - added;
            if (this_chunk > chunk_size) {
                this_chunk = chunk_size;
            }
            void* pool = heap_caps_malloc(this_chunk, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (pool == nullptr || lv_mem_add_pool(pool, this_chunk) == nullptr) {
                if (pool != nullptr) {
                    heap_caps_free(pool);
                }
                ESP_LOGE(TAG, "Failed to add %uKB LVGL PSRAM pool (added %uKB)",
                         (unsigned)(this_chunk / 1024), (unsigned)(added / 1024));
                break;
            }
            added += this_chunk;
        }
        if (added == extra_total) {
            ESP_LOGI(TAG, "Added %uKB LVGL pool in PSRAM", (unsigned)(added / 1024));
        }
#endif
        lv_image_cache_resize(2 * 1024 * 1024, true);
        ESP_LOGI(TAG, "Use 2MB of PSRAM for image cache");
    } else if (psram_size_mb >= 2) {
        lv_image_cache_resize(512 * 1024, true);
        ESP_LOGI(TAG, "Use 512KB of PSRAM for image cache");
    }
#endif

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
#if CONFIG_SOC_CPU_CORES_NUM > 1
    port_cfg.task_affinity = 1;
#endif
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    // SPI LCD still needs an internal DMA bounce buffer for PSRAM sources.
    // A full-frame transfer (~150KB) cannot allocate that bounce buffer, so
    // keep a small DMA strip in internal SRAM and partial refresh.
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 24),
        .double_buffer = true,
        .trans_size = 0,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags =
            {
                .buff_dma = 1,
                .buff_spiram = 0,
                .sw_rotate = 0,
                .swap_bytes = 1,
                .full_refresh = 0,
                .direct_mode = 0,
            },
    };

    display_ = lvgl_port_add_disp(&display_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

// RGB LCD implementation
RgbLcdDisplay::RgbLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                             int width, int height, int offset_x, int offset_y, bool mirror_x,
                             bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    // draw black
    std::vector<uint16_t> buffer(width_, 0x0000);
    for (int y = 0; y < height_; y++) {
        esp_lcd_panel_draw_bitmap(panel_, 0, y, width_, y + 1, buffer.data());
    }

    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    port_cfg.task_priority = 1;
    port_cfg.timer_period_ms = 50;
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .buffer_size = static_cast<uint32_t>(width_ * 20),
        .double_buffer = true,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = 1,
                .swap_bytes = 0,
                .full_refresh = 1,
                .direct_mode = 1,
            },
    };

    const lvgl_port_display_rgb_cfg_t rgb_cfg = {.flags = {
                                                     .bb_mode = true,
                                                     .avoid_tearing = true,
                                                 }};

    display_ = lvgl_port_add_disp_rgb(&display_cfg, &rgb_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add RGB display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

MipiLcdDisplay::MipiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel,
                               int width, int height, int offset_x, int offset_y, bool mirror_x,
                               bool mirror_y, bool swap_xy)
    : LcdDisplay(panel_io, panel, width, height) {
    ESP_LOGI(TAG, "Initialize LVGL library");
    lv_init();

    ESP_LOGI(TAG, "Initialize LVGL port");
    lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    lvgl_port_init(&port_cfg);

    ESP_LOGI(TAG, "Adding LCD display");
    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = panel_io,
        .panel_handle = panel,
        .control_handle = nullptr,
        .buffer_size = static_cast<uint32_t>(width_ * 50),
        .double_buffer = false,
        .hres = static_cast<uint32_t>(width_),
        .vres = static_cast<uint32_t>(height_),
        .monochrome = false,
        /* Rotation values must be same as used in esp_lcd for initial settings of the screen */
        .rotation =
            {
                .swap_xy = swap_xy,
                .mirror_x = mirror_x,
                .mirror_y = mirror_y,
            },
        .flags =
            {
                .buff_dma = true,
                .buff_spiram = false,
                .sw_rotate = true,
            },
    };

    const lvgl_port_display_dsi_cfg_t dpi_cfg = {.flags = {
                                                     .avoid_tearing = false,
                                                 }};
    display_ = lvgl_port_add_disp_dsi(&disp_cfg, &dpi_cfg);
    if (display_ == nullptr) {
        ESP_LOGE(TAG, "Failed to add display");
        return;
    }

    if (offset_x != 0 || offset_y != 0) {
        lv_display_set_offset(display_, offset_x, offset_y);
    }
}

LcdDisplay::~LcdDisplay() {
    if (alive_token_) {
        alive_token_->store(false);
    }
    ++emotion_seq_;
    StopLiveCameraView();
    SetPreviewImage(nullptr);

    if (live_cam_overlay_ != nullptr) {
        lv_obj_del(live_cam_overlay_);
        live_cam_overlay_ = nullptr;
    }
    if (board_overlay_ != nullptr) {
        lv_obj_del(board_overlay_);
        board_overlay_ = nullptr;
    }
    if (pc_monitor_overlay_ != nullptr) {
        lv_obj_del(pc_monitor_overlay_);
        pc_monitor_overlay_ = nullptr;
    }
    for (int i = 0; i < 2; i++) {
        if (live_cam_buf_[i] != nullptr) {
            heap_caps_free(live_cam_buf_[i]);
            live_cam_buf_[i] = nullptr;
        }
    }

    // Clean up GIF controller
    if (gif_controller_) {
        gif_controller_->Stop(false);
        if (emoji_image_ != nullptr) {
            lv_image_set_src(emoji_image_, nullptr);
        }
        gif_controller_.reset();
    }

    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
        esp_timer_delete(preview_timer_);
    }

    if (preview_image_ != nullptr) {
        lv_obj_del(preview_image_);
    }
    if (chat_message_label_ != nullptr) {
        lv_obj_del(chat_message_label_);
    }
    if (emoji_label_ != nullptr) {
        lv_obj_del(emoji_label_);
    }
    if (emoji_image_ != nullptr) {
        lv_obj_del(emoji_image_);
    }
    if (emoji_box_ != nullptr) {
        lv_obj_del(emoji_box_);
    }
    if (content_ != nullptr) {
        lv_obj_del(content_);
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_del(bottom_bar_);
    }
    if (status_bar_ != nullptr) {
        lv_obj_del(status_bar_);
    }
    if (top_bar_ != nullptr) {
        lv_obj_del(top_bar_);
    }
    if (side_bar_ != nullptr) {
        lv_obj_del(side_bar_);
    }
    if (container_ != nullptr) {
        lv_obj_del(container_);
    }
    if (display_ != nullptr) {
        lv_display_delete(display_);
    }

    if (panel_ != nullptr) {
        esp_lcd_panel_del(panel_);
    }
    if (panel_io_ != nullptr) {
        esp_lcd_panel_io_del(panel_io_);
    }
}

bool LcdDisplay::Lock(int timeout_ms) { return lvgl_port_lock(timeout_ms); }

void LcdDisplay::Unlock() { lvgl_port_unlock(); }

void LcdDisplay::ShowEmotion() {
    // Message cleanup must restore the selected renderer, not the boot logo.
    if (emoji_label_ != nullptr) {
        if (emotion_uses_image_) {
            lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    if (emoji_image_ != nullptr) {
        if (emotion_uses_image_) {
            lv_obj_remove_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        }
    }
    bool cam_or_preview =
        live_cam_active_.load() ||
        (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
    if (emotion_uses_image_ && gif_controller_ && !gif_controller_->IsPlaying() && !cam_or_preview) {
        gif_controller_->Resume();
    }
}

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
void LcdDisplay::SetupUI() {
    // Prevent duplicate calls - if already called, return early
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();  // Mark SetupUI as called
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);
    lv_obj_set_style_bg_color(screen, lvgl_theme->background_color(), 0);

    /* Container */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_flex_flow(container_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_pad_row(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    /* Layer 1: Top bar - for status icons */
    top_bar_ = lv_obj_create(container_);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);  // 50% opacity background
    lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(top_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_left(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(top_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);

    // Left icon
    network_label_ = lv_label_create(top_bar_);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);

    // Right icons container
    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_margin_left(battery_label_, lvgl_theme->spacing(2), 0);

    /* Layer 2: Status bar - for center text labels */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);  // Transparent background
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_style_pad_bottom(status_bar_, lvgl_theme->spacing(2), 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);  // Use absolute positioning
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);        // Overlap with top_bar_

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.8);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.8);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);

    /* Content - Chat area */
    content_ = lv_obj_create(container_);
    lv_obj_set_style_radius(content_, 0, 0);
    lv_obj_set_width(content_, LV_HOR_RES);
    lv_obj_set_flex_grow(content_, 1);
    lv_obj_set_style_pad_all(content_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(content_, 0, 0);
    lv_obj_set_style_bg_color(content_, lvgl_theme->chat_background_color(),
                              0);  // Background for chat area

    // Enable scrolling for chat content
    lv_obj_set_scrollbar_mode(content_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_scroll_dir(content_, LV_DIR_VER);

    // Create a flex container for chat messages
    lv_obj_set_flex_flow(content_, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(content_, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(content_, lvgl_theme->spacing(4), 0);  // Space between messages

    // We'll create chat messages dynamically in SetChatMessage
    chat_message_label_ = nullptr;

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);
    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);

    emoji_image_ = lv_img_create(screen);
    lv_obj_align(emoji_image_, LV_ALIGN_TOP_MID, 0,
                 text_font->line_height + lvgl_theme->spacing(8));
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    // Display AI logo while booting
    emoji_label_ = lv_label_create(screen);
    lv_obj_center(emoji_label_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    lv_label_set_text(emoji_label_, MATERIAL_SYMBOLS_ROBOT_2);
}
#if CONFIG_IDF_TARGET_ESP32P4
#define MAX_MESSAGES 40
#else
#define MAX_MESSAGES 20
#endif
void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!",
                 role, content);
    }
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG,
                     "SetChatMessage('%s', '%s') failed: content_ is nullptr (SetupUI() was called "
                     "but container not created)",
                     role, content);
        }
        return;
    }

    // Check if message count exceeds limit
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (child_count >= MAX_MESSAGES) {
        // Delete the oldest message (first child object)
        lv_obj_t* first_child = lv_obj_get_child(content_, 0);
        if (first_child != nullptr) {
            lv_obj_del(first_child);
            // Refresh child count after deletion
            child_count = lv_obj_get_child_cnt(content_);
        }
        // Scroll to the last message immediately (get last_child after deletion)
        if (child_count > 0) {
            lv_obj_t* last_child = lv_obj_get_child(content_, child_count - 1);
            if (last_child != nullptr && lv_obj_is_valid(last_child)) {
                lv_obj_scroll_to_view_recursive(last_child, LV_ANIM_OFF);
            }
        }
    }

    // Collapse system messages (if it's a system message, check if the last message is also a
    // system message)
    if (strcmp(role, "system") == 0) {
        // Refresh child count to get accurate count after potential deletion above
        child_count = lv_obj_get_child_cnt(content_);
        if (child_count > 0) {
            // Get the last message container
            lv_obj_t* last_container = lv_obj_get_child(content_, child_count - 1);
            if (last_container != nullptr && lv_obj_is_valid(last_container) &&
                lv_obj_get_child_cnt(last_container) > 0) {
                // Get the bubble inside the container
                lv_obj_t* last_bubble = lv_obj_get_child(last_container, 0);
                if (last_bubble != nullptr && lv_obj_is_valid(last_bubble)) {
                    // Check if bubble type is system message
                    void* bubble_type_ptr = lv_obj_get_user_data(last_bubble);
                    if (bubble_type_ptr != nullptr &&
                        strcmp((const char*)bubble_type_ptr, "system") == 0) {
                        // If the last message is also a system message, delete it
                        lv_obj_del(last_container);
                    }
                }
            }
        }
    } else {
        // Hide the centered AI logo
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // Avoid empty message boxes
    if (strlen(content) == 0) {
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);

    // Create a message bubble
    lv_obj_t* msg_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(msg_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(msg_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(msg_bubble, 0, 0);
    lv_obj_set_style_pad_all(msg_bubble, lvgl_theme->spacing(4), 0);

    // Create the message text
    lv_obj_t* msg_text = lv_label_create(msg_bubble);
    lv_label_set_text(msg_text, content);

    // Calculate bubble width constraints
    lv_coord_t max_width = LV_HOR_RES * 85 / 100 - 16;  // 85% of screen width
    lv_coord_t min_width = 20;

    // Let LVGL calculate the natural text width first
    lv_obj_set_width(msg_text, LV_SIZE_CONTENT);
    lv_obj_update_layout(msg_text);
    lv_coord_t text_width = lv_obj_get_width(msg_text);

    // Ensure text width is not less than minimum width
    if (text_width < min_width) {
        text_width = min_width;
    }

    // Constrain to max width
    lv_coord_t bubble_width = (text_width < max_width) ? text_width : max_width;

    // Set message text width
    lv_obj_set_width(msg_text, bubble_width);
    lv_label_set_long_mode(msg_text, LV_LABEL_LONG_WRAP);

    // Set bubble width
    lv_obj_set_width(msg_bubble, bubble_width);
    lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

    // Set alignment and style based on message role
    if (strcmp(role, "user") == 0) {
        // User messages are right-aligned with green background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->user_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);

        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"user");

        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "assistant") == 0) {
        // Assistant messages are left-aligned with white background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->assistant_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->text_color(), 0);

        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"assistant");

        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    } else if (strcmp(role, "system") == 0) {
        // System messages are center-aligned with light gray background
        lv_obj_set_style_bg_color(msg_bubble, lvgl_theme->system_bubble_color(), 0);
        lv_obj_set_style_bg_opa(msg_bubble, LV_OPA_70, 0);
        // Set text color for contrast
        lv_obj_set_style_text_color(msg_text, lvgl_theme->system_text_color(), 0);

        // Set custom attribute to mark bubble type
        lv_obj_set_user_data(msg_bubble, (void*)"system");

        // Set appropriate width for content
        lv_obj_set_width(msg_bubble, LV_SIZE_CONTENT);
        lv_obj_set_height(msg_bubble, LV_SIZE_CONTENT);

        // Don't grow
        lv_obj_set_style_flex_grow(msg_bubble, 0, 0);
    }

    // Create a full-width container for user messages to ensure right alignment
    if (strcmp(role, "user") == 0) {
        // Create a full-width container
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);

        // Make container transparent and borderless
        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);

        // Move the message bubble into this container
        lv_obj_set_parent(msg_bubble, container);

        // Right align the bubble in the container
        lv_obj_align(msg_bubble, LV_ALIGN_RIGHT_MID, -25, 0);

        // Auto-scroll to this container
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else if (strcmp(role, "system") == 0) {
        // Create full-width container for system messages to ensure center alignment
        lv_obj_t* container = lv_obj_create(content_);
        lv_obj_set_width(container, LV_HOR_RES);
        lv_obj_set_height(container, LV_SIZE_CONTENT);

        lv_obj_set_style_bg_opa(container, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_style_pad_all(container, 0, 0);

        lv_obj_set_parent(msg_bubble, container);
        lv_obj_align(msg_bubble, LV_ALIGN_CENTER, 0, 0);
        lv_obj_scroll_to_view_recursive(container, LV_ANIM_ON);
    } else {
        // For assistant messages
        // Left align assistant messages
        lv_obj_align(msg_bubble, LV_ALIGN_LEFT_MID, 0, 0);

        // Auto-scroll to the message bubble
        lv_obj_scroll_to_view_recursive(msg_bubble, LV_ANIM_ON);
    }

    // Store reference to the latest message label
    chat_message_label_ = msg_text;
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        return;
    }

    if (image == nullptr) {
        return;
    }

    auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    // Create a message bubble for image preview
    lv_obj_t* img_bubble = lv_obj_create(content_);
    lv_obj_set_style_radius(img_bubble, 8, 0);
    lv_obj_set_scrollbar_mode(img_bubble, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_border_width(img_bubble, 0, 0);
    lv_obj_set_style_pad_all(img_bubble, lvgl_theme->spacing(4), 0);

    // Set image bubble background color (similar to system message)
    lv_obj_set_style_bg_color(img_bubble, lvgl_theme->assistant_bubble_color(), 0);
    lv_obj_set_style_bg_opa(img_bubble, LV_OPA_70, 0);

    // Set custom attribute to mark bubble type
    lv_obj_set_user_data(img_bubble, (void*)"image");

    // Create the image object inside the bubble
    lv_obj_t* preview_image = lv_image_create(img_bubble);

    // Calculate appropriate size for the image
    lv_coord_t max_width = LV_HOR_RES * 70 / 100;   // 70% of screen width
    lv_coord_t max_height = LV_VER_RES * 50 / 100;  // 50% of screen height

    // Calculate zoom factor to fit within maximum dimensions
    auto img_dsc = image->image_dsc();
    lv_coord_t img_width = img_dsc->header.w;
    lv_coord_t img_height = img_dsc->header.h;
    if (img_width == 0 || img_height == 0) {
        img_width = max_width;
        img_height = max_height;
        ESP_LOGW(TAG, "Invalid image dimensions: %ld x %ld, using default dimensions: %ld x %ld",
                 img_width, img_height, max_width, max_height);
    }

    lv_coord_t zoom_w = (max_width * 256) / img_width;
    lv_coord_t zoom_h = (max_height * 256) / img_height;
    lv_coord_t zoom = (zoom_w < zoom_h) ? zoom_w : zoom_h;

    // Ensure zoom doesn't exceed 256 (100%)
    if (zoom > 256)
        zoom = 256;

    // Set image properties
    lv_image_set_src(preview_image, img_dsc);
    lv_image_set_scale(preview_image, zoom);

    // Add event handler to clean up LvglImage when image is deleted
    // We need to transfer ownership of the unique_ptr to the event callback
    LvglImage* raw_image = image.release();  // Release ownership of smart pointer
    lv_obj_add_event_cb(
        preview_image,
        [](lv_event_t* e) {
            LvglImage* img = (LvglImage*)lv_event_get_user_data(e);
            if (img != nullptr) {
                delete img;  // Properly release memory by deleting LvglImage object
            }
        },
        LV_EVENT_DELETE, (void*)raw_image);

    // Calculate actual scaled image dimensions
    lv_coord_t scaled_width = (img_width * zoom) / 256;
    lv_coord_t scaled_height = (img_height * zoom) / 256;

    // Set bubble size to be 16 pixels larger than the image (8 pixels on each side)
    lv_obj_set_width(img_bubble, scaled_width + 16);
    lv_obj_set_height(img_bubble, scaled_height + 16);

    // Don't grow in flex layout
    lv_obj_set_style_flex_grow(img_bubble, 0, 0);

    // Center the image within the bubble
    lv_obj_center(preview_image);

    // Left align the image bubble like assistant messages
    lv_obj_align(img_bubble, LV_ALIGN_LEFT_MID, 0, 0);

    // Auto-scroll to the image bubble
    lv_obj_scroll_to_view_recursive(img_bubble, LV_ANIM_ON);
}

void LcdDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (content_ == nullptr || role == nullptr || content == nullptr) {
        return;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(content_); ++i) {
        auto container = lv_obj_get_child(content_, i);
        auto bubble = container;
        auto bubble_role = static_cast<const char*>(lv_obj_get_user_data(bubble));
        if (bubble_role == nullptr && lv_obj_get_child_cnt(bubble) > 0) {
            bubble = lv_obj_get_child(bubble, 0);
            bubble_role = static_cast<const char*>(lv_obj_get_user_data(bubble));
        }
        if (bubble_role == nullptr || strcmp(bubble_role, role) != 0 ||
            lv_obj_get_child_cnt(bubble) == 0) {
            continue;
        }
        auto label = lv_obj_get_child(bubble, 0);
        if (strcmp(lv_label_get_text(label), content) != 0) {
            continue;
        }
        if (chat_message_label_ == label) {
            chat_message_label_ = nullptr;
        }
        lv_obj_del(container);
        if (lv_obj_get_child_cnt(content_) == 0) {
            ShowEmotion();
        }
        return;
    }
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    if (content_ == nullptr) {
        return;
    }

    // Use lv_obj_clean to delete all children of content_ (chat message bubbles)
    lv_obj_clean(content_);

    // Reset chat_message_label_ as it has been deleted
    chat_message_label_ = nullptr;

    ShowEmotion();

    ESP_LOGI(TAG, "Chat messages cleared");
}
#else
void LcdDisplay::SetupUI() {
    // Prevent duplicate calls - if already called, return early
    if (setup_ui_called_) {
        ESP_LOGW(TAG, "SetupUI() called multiple times, skipping duplicate call");
        return;
    }

    Display::SetupUI();  // Mark SetupUI as called
    DisplayLockGuard lock(this);
    LvglTheme* lvgl_theme = static_cast<LvglTheme*>(current_theme_);
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    auto screen = lv_screen_active();
    lv_obj_set_style_text_font(screen, text_font, 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);

    /* Container - pure black background */
    container_ = lv_obj_create(screen);
    lv_obj_set_size(container_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_style_radius(container_, 0, 0);
    lv_obj_set_style_pad_all(container_, 0, 0);
    lv_obj_set_style_border_width(container_, 0, 0);
    lv_obj_set_style_bg_color(container_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(container_, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(container_, lvgl_theme->border_color(), 0);

    /* Bottom layer: emoji_box_ - full-screen centered display */
    emoji_box_ = lv_obj_create(screen);
    lv_obj_set_size(emoji_box_, LV_HOR_RES, LV_VER_RES);
    lv_obj_set_scrollbar_mode(emoji_box_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_bg_color(emoji_box_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(emoji_box_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(emoji_box_, 0, 0);
    lv_obj_set_style_border_width(emoji_box_, 0, 0);
    lv_obj_align(emoji_box_, LV_ALIGN_CENTER, 0, 0);

    emoji_label_ = lv_label_create(emoji_box_);
    lv_obj_set_style_text_font(emoji_label_, large_icon_font, 0);
    lv_obj_set_style_text_color(emoji_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_center(emoji_label_);
    lv_label_set_text(emoji_label_, MATERIAL_SYMBOLS_ROBOT_2);

    emoji_image_ = lv_img_create(emoji_box_);
    lv_obj_set_size(emoji_image_, LV_HOR_RES, LV_VER_RES);
    lv_obj_center(emoji_image_);
    lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);

    /* Signboard overlay anchored over clock_board.gif blank interior (x=30..210, y=163..225) */
    board_overlay_ = lv_obj_create(screen);
    lv_obj_set_size(board_overlay_, 180, 62);
    lv_obj_align(board_overlay_, LV_ALIGN_TOP_MID, 0, 163);
    lv_obj_set_style_bg_opa(board_overlay_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(board_overlay_, 0, 0);
    lv_obj_set_style_pad_all(board_overlay_, 0, 0);
    lv_obj_set_scrollbar_mode(board_overlay_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(board_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);

#if LV_FONT_MONTSERRAT_36
    const lv_font_t* big_board_font = &lv_font_montserrat_36;
#else
    const lv_font_t* big_board_font = large_icon_font;
#endif

    board_big_label_ = lv_label_create(board_overlay_);
    lv_obj_set_style_text_font(board_big_label_, big_board_font, 0);
    lv_obj_set_style_text_color(board_big_label_, lv_color_hex(0xFF2E93), 0);
    lv_obj_set_style_text_align(board_big_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(board_big_label_, "");
    lv_obj_align(board_big_label_, LV_ALIGN_TOP_MID, 0, 1);

    board_sub_label_ = lv_label_create(board_overlay_);
    lv_obj_set_width(board_sub_label_, 114);
    lv_obj_set_style_text_color(board_sub_label_, lv_color_hex(0xFF69B4), 0);
    lv_obj_set_style_text_align(board_sub_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_long_mode(board_sub_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(board_sub_label_, "");
    lv_obj_align(board_sub_label_, LV_ALIGN_TOP_MID, 0, 38);

    board_bar_track_ = lv_obj_create(board_overlay_);
    lv_obj_set_size(board_bar_track_, 104, 4);
    lv_obj_align(board_bar_track_, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_obj_set_style_radius(board_bar_track_, 2, 0);
    lv_obj_set_style_border_width(board_bar_track_, 0, 0);
    lv_obj_set_style_pad_all(board_bar_track_, 0, 0);
    lv_obj_set_style_bg_color(board_bar_track_, lv_color_hex(0xFBCFE8), 0);
    lv_obj_set_style_bg_opa(board_bar_track_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(board_bar_track_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(board_bar_track_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(board_bar_track_, LV_OBJ_FLAG_HIDDEN);

    board_bar_fill_ = lv_obj_create(board_bar_track_);
    lv_obj_set_size(board_bar_fill_, 0, 4);
    lv_obj_align(board_bar_fill_, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_radius(board_bar_fill_, 2, 0);
    lv_obj_set_style_border_width(board_bar_fill_, 0, 0);
    lv_obj_set_style_pad_all(board_bar_fill_, 0, 0);
    lv_obj_set_style_bg_color(board_bar_fill_, lv_color_hex(0xE11D48), 0);
    lv_obj_set_style_bg_opa(board_bar_fill_, LV_OPA_COVER, 0);
    lv_obj_set_scrollbar_mode(board_bar_fill_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(board_bar_fill_, LV_OBJ_FLAG_SCROLLABLE);

    board_note_title_label_ = lv_label_create(board_overlay_);
    lv_obj_set_width(board_note_title_label_, 114);
    lv_obj_set_style_text_color(board_note_title_label_, lv_color_hex(0xFF2E93), 0);
    lv_obj_set_style_text_align(board_note_title_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(board_note_title_label_, "");
    lv_obj_align(board_note_title_label_, LV_ALIGN_TOP_MID, 0, 2);
    lv_obj_add_flag(board_note_title_label_, LV_OBJ_FLAG_HIDDEN);

    board_note_body_label_ = lv_label_create(board_overlay_);
    lv_obj_set_width(board_note_body_label_, 114);
    lv_obj_set_style_max_height(board_note_body_label_, 38, 0);
    lv_obj_set_style_text_color(board_note_body_label_, lv_color_hex(0x1F2937), 0);
    lv_obj_set_style_text_align(board_note_body_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_line_space(board_note_body_label_, 0, 0);
    lv_label_set_long_mode(board_note_body_label_, LV_LABEL_LONG_WRAP);
    lv_label_set_text(board_note_body_label_, "");
    lv_obj_align(board_note_body_label_, LV_ALIGN_TOP_MID, 0, 20);
    lv_obj_add_flag(board_note_body_label_, LV_OBJ_FLAG_HIDDEN);

    /* PC Monitor overlay aligned pixel-for-pixel with pc_monitor.gif baked-in layout.
     * Overlay origin is screen (x=18, y=112), size 204x119.
     * Baked-in elements on pc_monitor.gif:
     *   - Left labels: CPU, RAM, Disk, Temp
     *   - 4 bar tracks: screen x=72..171 (w=100), y=117, 142, 167, 192 (h=13, pitch=25)
     *   - Right "--" placeholders: screen x=201..213, y=123..126 (+25px)
     *   - Bottom icons: ▼ (x=29..38) + "--" (x=42..52), ▲ (x=127..136) + "--" (x=140..150) at y=223..225
     */
    pc_monitor_overlay_ = lv_obj_create(screen);
    lv_obj_set_size(pc_monitor_overlay_, 204, 119);
    lv_obj_align(pc_monitor_overlay_, LV_ALIGN_TOP_MID, 0, 112);
    lv_obj_set_style_bg_opa(pc_monitor_overlay_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pc_monitor_overlay_, 0, 0);
    lv_obj_set_style_pad_all(pc_monitor_overlay_, 0, 0);
    lv_obj_set_scrollbar_mode(pc_monitor_overlay_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_remove_flag(pc_monitor_overlay_, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);

    // Only create row-4 label as an opaque white mask when falling back from "Temp" to e.g. "Pin"
    pc_metric_name_[3] = lv_label_create(pc_monitor_overlay_);
    lv_obj_set_size(pc_metric_name_[3], 46, 20);
    lv_obj_set_pos(pc_metric_name_[3], 6, 78);
    lv_obj_set_style_bg_color(pc_metric_name_[3], lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(pc_metric_name_[3], LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(pc_metric_name_[3], lv_color_hex(0x5B1F37), 0);
    lv_obj_set_style_text_align(pc_metric_name_[3], LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(pc_metric_name_[3], "Pin");
    lv_obj_add_flag(pc_metric_name_[3], LV_OBJ_FLAG_HIDDEN);

    for (int i = 0; i < 4; i++) {
        int32_t bar_y = 5 + i * 25;
        lv_obj_t* track = lv_obj_create(pc_monitor_overlay_);
        lv_obj_set_size(track, 100, 13);
        lv_obj_set_pos(track, 54, bar_y);
        lv_obj_set_style_radius(track, 6, 0);
        lv_obj_set_style_border_width(track, 0, 0);
        lv_obj_set_style_pad_all(track, 0, 0);
        lv_obj_set_style_bg_color(track, lv_color_hex(0xFCE7F3), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_scrollbar_mode(track, LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(track, LV_OBJ_FLAG_SCROLLABLE);

        pc_metric_bar_fill_[i] = lv_obj_create(track);
        lv_obj_set_size(pc_metric_bar_fill_[i], 0, 13);
        lv_obj_align(pc_metric_bar_fill_[i], LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_radius(pc_metric_bar_fill_[i], 6, 0);
        lv_obj_set_style_border_width(pc_metric_bar_fill_[i], 0, 0);
        lv_obj_set_style_pad_all(pc_metric_bar_fill_[i], 0, 0);
        lv_obj_set_style_bg_color(pc_metric_bar_fill_[i], lv_color_hex(0xEC4899), 0);
        lv_obj_set_style_bg_opa(pc_metric_bar_fill_[i], LV_OPA_COVER, 0);
        lv_obj_set_scrollbar_mode(pc_metric_bar_fill_[i], LV_SCROLLBAR_MODE_OFF);
        lv_obj_remove_flag(pc_metric_bar_fill_[i], LV_OBJ_FLAG_SCROLLABLE);

        // Opaque white background cleanly masks baked-in "--" dashes at screen x=201..213
        pc_metric_val_[i] = lv_label_create(pc_monitor_overlay_);
        lv_obj_set_size(pc_metric_val_[i], 44, 18);
        lv_obj_set_pos(pc_metric_val_[i], 157, 3 + i * 25);
        lv_obj_set_style_bg_color(pc_metric_val_[i], lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_opa(pc_metric_val_[i], LV_OPA_COVER, 0);
        lv_obj_set_style_text_color(pc_metric_val_[i], lv_color_hex(0xE11D48), 0);
        lv_obj_set_style_text_align(pc_metric_val_[i], LV_TEXT_ALIGN_RIGHT, 0);
        lv_label_set_text(pc_metric_val_[i], "--");
    }

    // Bottom network labels sit immediately right of baked ▼/▲ icons and mask baked "--"
    pc_net_down_label_ = lv_label_create(pc_monitor_overlay_);
    lv_obj_set_size(pc_net_down_label_, 82, 16);
    lv_obj_set_pos(pc_net_down_label_, 23, 102);
    lv_obj_set_style_bg_color(pc_net_down_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(pc_net_down_label_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(pc_net_down_label_, lv_color_hex(0x5B1F37), 0);
    lv_obj_set_style_text_align(pc_net_down_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(pc_net_down_label_, "0 KB/s");

    pc_net_up_label_ = lv_label_create(pc_monitor_overlay_);
    lv_obj_set_size(pc_net_up_label_, 80, 16);
    lv_obj_set_pos(pc_net_up_label_, 121, 102);
    lv_obj_set_style_bg_color(pc_net_up_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(pc_net_up_label_, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(pc_net_up_label_, lv_color_hex(0x5B1F37), 0);
    lv_obj_set_style_text_align(pc_net_up_label_, LV_TEXT_ALIGN_LEFT, 0);
    lv_label_set_text(pc_net_up_label_, "0 KB/s");

    pc_offline_label_ = lv_label_create(pc_monitor_overlay_);
    lv_obj_set_size(pc_offline_label_, 194, 110);
    lv_obj_set_style_bg_color(pc_offline_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(pc_offline_label_, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(pc_offline_label_, 8, 0);
    lv_obj_set_style_pad_top(pc_offline_label_, 34, 0);
    lv_obj_set_style_text_color(pc_offline_label_, lv_color_hex(0x5B1F37), 0);
    lv_obj_set_style_text_align(pc_offline_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_label_set_text(pc_offline_label_, "PC Offline\nDang cho ket noi...");
    lv_obj_center(pc_offline_label_);
    lv_obj_add_flag(pc_offline_label_, LV_OBJ_FLAG_HIDDEN);

    /* Middle layer: preview_image_ - centered display */
    preview_image_ = lv_image_create(screen);
    lv_obj_set_size(preview_image_, width_ / 2, height_ / 2);
    lv_obj_align(preview_image_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);

    /* Layer 1: Top bar - fully transparent overlay (no white strip) */
    top_bar_ = lv_obj_create(screen);
    lv_obj_set_size(top_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(top_bar_, 0, 0);
    lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top_bar_, 0, 0);
    lv_obj_set_style_pad_all(top_bar_, 0, 0);
    lv_obj_set_style_pad_top(top_bar_, 4, 0);
    lv_obj_set_style_pad_bottom(top_bar_, 0, 0);
    lv_obj_set_style_pad_left(top_bar_, 6, 0);
    lv_obj_set_style_pad_right(top_bar_, 8, 0);
    lv_obj_set_flex_flow(top_bar_, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top_bar_, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(top_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(top_bar_, LV_ALIGN_TOP_MID, 0, 0);

    // Top-left: white Wi-Fi icon + white HH:MM clock
    lv_obj_t* left_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(left_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(left_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(left_icons, 0, 0);
    lv_obj_set_style_pad_all(left_icons, 0, 0);
    lv_obj_set_style_pad_column(left_icons, 4, 0);
    lv_obj_set_flex_flow(left_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(left_icons, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(left_icons, LV_SCROLLBAR_MODE_OFF);

    network_label_ = lv_label_create(left_icons);
    lv_label_set_text(network_label_, "");
    lv_obj_set_style_text_font(network_label_, icon_font, 0);
    lv_obj_set_style_text_color(network_label_, lv_color_hex(0xFFFFFF), 0);

    clock_label_ = lv_label_create(left_icons);
    lv_label_set_text(clock_label_, "");
    lv_obj_set_style_text_font(clock_label_, text_font, 0);
    lv_obj_set_style_text_color(clock_label_, lv_color_hex(0xFFFFFF), 0);

    // Top-right: mute/battery icons + compact color-coded status dot
    lv_obj_t* right_icons = lv_obj_create(top_bar_);
    lv_obj_set_size(right_icons, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(right_icons, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(right_icons, 0, 0);
    lv_obj_set_style_pad_all(right_icons, 0, 0);
    lv_obj_set_style_pad_column(right_icons, 4, 0);
    lv_obj_set_flex_flow(right_icons, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right_icons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_scrollbar_mode(right_icons, LV_SCROLLBAR_MODE_OFF);

    mute_label_ = lv_label_create(right_icons);
    lv_label_set_text(mute_label_, "");
    lv_obj_set_style_text_font(mute_label_, icon_font, 0);
    lv_obj_set_style_text_color(mute_label_, lv_color_hex(0xFFFFFF), 0);

    battery_label_ = lv_label_create(right_icons);
    lv_label_set_text(battery_label_, "");
    lv_obj_set_style_text_font(battery_label_, icon_font, 0);
    lv_obj_set_style_text_color(battery_label_, lv_color_hex(0xFFFFFF), 0);

    status_dot_ = lv_obj_create(right_icons);
    lv_obj_set_size(status_dot_, 8, 8);
    lv_obj_set_style_radius(status_dot_, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(status_dot_, 0, 0);
    lv_obj_set_style_pad_all(status_dot_, 0, 0);
    lv_obj_set_style_bg_opa(status_dot_, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(status_dot_, lv_color_hex(0xF59E0B), 0);
    lv_obj_set_scrollbar_mode(status_dot_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_flag(status_dot_, LV_OBJ_FLAG_HIDDEN);
    UpdateStatusDotLocked();

    /* Layer 2: Status bar - keep hidden status_label_ and brief floating notifications */
    status_bar_ = lv_obj_create(screen);
    lv_obj_set_size(status_bar_, LV_HOR_RES, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(status_bar_, 0, 0);
    lv_obj_set_style_bg_opa(status_bar_, LV_OPA_TRANSP, 0);  // Transparent background
    lv_obj_set_style_border_width(status_bar_, 0, 0);
    lv_obj_set_style_pad_all(status_bar_, 0, 0);
    lv_obj_set_style_pad_top(status_bar_, 4, 0);
    lv_obj_set_style_pad_bottom(status_bar_, 2, 0);
    lv_obj_set_scrollbar_mode(status_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_style_layout(status_bar_, LV_LAYOUT_NONE, 0);  // Use absolute positioning
    lv_obj_align(status_bar_, LV_ALIGN_TOP_MID, 0, 0);        // Overlap with top_bar_

    notification_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(notification_label_, LV_HOR_RES * 0.75);
    lv_obj_set_style_text_align(notification_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(notification_label_, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_color(notification_label_, lv_color_hex(0x000000), 0);
    lv_obj_set_style_bg_opa(notification_label_, LV_OPA_70, 0);
    lv_obj_set_style_radius(notification_label_, 6, 0);
    lv_obj_set_style_pad_all(notification_label_, 4, 0);
    lv_label_set_text(notification_label_, "");
    lv_obj_align(notification_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(notification_label_, LV_OBJ_FLAG_HIDDEN);

    status_label_ = lv_label_create(status_bar_);
    lv_obj_set_width(status_label_, LV_HOR_RES * 0.75);
    lv_label_set_long_mode(status_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(status_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(status_label_, lv_color_hex(0xFFFFFF), 0);
    lv_label_set_text(status_label_, Lang::Strings::INITIALIZING);
    lv_obj_align(status_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(status_label_, LV_OBJ_FLAG_HIDDEN);

#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
    /* Bottom bar - auto height, grows upward with wrapped text */
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_width(bottom_bar_, LV_HOR_RES);
    lv_obj_set_height(bottom_bar_, LV_SIZE_CONTENT);
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_50, 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* chat_message_label_ placed in bottom_bar_, multiline wrapped display */
    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);  // Hide until there is content
#else
    /* Top layer: Bottom bar - fixed height at bottom */
    bottom_bar_ = lv_obj_create(screen);
    lv_obj_set_size(bottom_bar_, LV_HOR_RES, text_font->line_height + lvgl_theme->spacing(8));
    lv_obj_set_style_radius(bottom_bar_, 0, 0);
    lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    lv_obj_set_style_text_color(bottom_bar_, lvgl_theme->text_color(), 0);
    lv_obj_set_style_pad_all(bottom_bar_, 0, 0);
    lv_obj_set_style_pad_left(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_pad_right(bottom_bar_, lvgl_theme->spacing(4), 0);
    lv_obj_set_style_border_width(bottom_bar_, 0, 0);
    lv_obj_set_scrollbar_mode(bottom_bar_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);

    /* chat_message_label_ placed in bottom_bar_, single-line horizontal scroll */
    chat_message_label_ = lv_label_create(bottom_bar_);
    lv_label_set_text(chat_message_label_, "");
    lv_obj_set_width(chat_message_label_, LV_HOR_RES - lvgl_theme->spacing(8));
    lv_label_set_long_mode(chat_message_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_align(chat_message_label_, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    lv_obj_align(chat_message_label_, LV_ALIGN_CENTER, 0, 0);

    // Start scrolling after a delay (short text won't scroll)
    static lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_delay(&a, 1000);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_obj_set_style_anim(chat_message_label_, &a, LV_PART_MAIN);
    lv_obj_set_style_anim_duration(chat_message_label_, lv_anim_speed_clamped(60, 300, 60000),
                                   LV_PART_MAIN);
    lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);  // Hide until there is content
#endif

    low_battery_popup_ = lv_obj_create(screen);
    lv_obj_set_scrollbar_mode(low_battery_popup_, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_size(low_battery_popup_, LV_HOR_RES * 0.9, text_font->line_height * 2);
    lv_obj_align(low_battery_popup_, LV_ALIGN_BOTTOM_MID, 0, -lvgl_theme->spacing(4));
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);
    lv_obj_set_style_radius(low_battery_popup_, lvgl_theme->spacing(4), 0);

    low_battery_label_ = lv_label_create(low_battery_popup_);
    lv_label_set_text(low_battery_label_, Lang::Strings::BATTERY_NEED_CHARGE);
    lv_obj_set_style_text_color(low_battery_label_, lv_color_white(), 0);
    lv_obj_center(low_battery_label_);
    lv_obj_add_flag(low_battery_popup_, LV_OBJ_FLAG_HIDDEN);
}

void LcdDisplay::SetPreviewImage(std::unique_ptr<LvglImage> image) {
    DisplayLockGuard lock(this);
    if (preview_image_ == nullptr) {
        ESP_LOGE(TAG, "Preview image is not initialized");
        return;
    }

    if (image == nullptr) {
        esp_timer_stop(preview_timer_);
        lv_obj_remove_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
        preview_image_cached_.reset();
        if (!live_cam_active_.load()) {
            if (emotion_uses_image_ &&
                (emotion_phase_ == EmotionPhase::kIn || emotion_phase_ == EmotionPhase::kOut) &&
                !target_emotion_.empty()) {
                current_emotion_ = target_emotion_;
                if (PlayGifAssetLocked(target_emotion_, false, ++emotion_seq_)) {
                    emotion_phase_ = EmotionPhase::kLoop;
                }
            } else if (emotion_uses_image_ && gif_controller_ && !gif_controller_->IsPlaying()) {
                gif_controller_->Resume();
            }
            if (emoji_image_ != nullptr) {
                lv_obj_invalidate(emoji_image_);
            }
            BoardMode bm = board_mode_.load();
            if (bm == BoardMode::kPcMonitor) {
                if (pc_monitor_overlay_ != nullptr) {
                    lv_obj_remove_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
                }
            } else if (bm != BoardMode::kNone && board_overlay_ != nullptr) {
                lv_obj_remove_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
            }
        }
        return;
    }

    preview_image_cached_ = std::move(image);
    auto img_dsc = preview_image_cached_->image_dsc();
    lv_image_set_src(preview_image_, img_dsc);
    if (img_dsc->header.w > 0 && img_dsc->header.h > 0) {
        // zoom factor 0.5
        lv_image_set_scale(preview_image_, 128 * width_ / img_dsc->header.w);
    }

    // Hide emoji_box_ and board_overlay_
    if (gif_controller_) {
        gif_controller_->Pause();
    }
    if (board_overlay_ != nullptr) {
        lv_obj_add_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (pc_monitor_overlay_ != nullptr) {
        lv_obj_add_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_add_flag(emoji_box_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    esp_timer_stop(preview_timer_);
    ESP_ERROR_CHECK(esp_timer_start_once(preview_timer_, PREVIEW_IMAGE_DURATION_MS * 1000));
}

bool LcdDisplay::StartLiveCameraView(const char* banner_text, const char* hint_text) {
    const size_t buf_bytes = static_cast<size_t>(width_) * static_cast<size_t>(height_) * sizeof(uint16_t);
    for (int i = 0; i < 2; i++) {
        if (live_cam_buf_[i] == nullptr) {
            live_cam_buf_[i] = static_cast<uint16_t*>(
                heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (live_cam_buf_[i] == nullptr) {
                ESP_LOGE(TAG, "Failed to allocate live camera buffer %d", i);
                return false;
            }
            bzero(&live_cam_dsc_[i], sizeof(lv_img_dsc_t));
            live_cam_dsc_[i].header.magic = LV_IMAGE_HEADER_MAGIC;
            live_cam_dsc_[i].header.cf = LV_COLOR_FORMAT_RGB565;
            live_cam_dsc_[i].header.w = width_;
            live_cam_dsc_[i].header.h = height_;
            live_cam_dsc_[i].header.stride = width_ * sizeof(uint16_t);
            live_cam_dsc_[i].data_size = buf_bytes;
            live_cam_dsc_[i].data = reinterpret_cast<const uint8_t*>(live_cam_buf_[i]);
        }
        memset(live_cam_buf_[i], 0, buf_bytes);
    }

    DisplayLockGuard lock(this);
    if (preview_timer_ != nullptr) {
        esp_timer_stop(preview_timer_);
    }
    if (preview_image_ != nullptr) {
        lv_obj_add_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    }
    if (live_cam_overlay_ == nullptr) {
        auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
        const lv_font_t* font = lvgl_theme && lvgl_theme->text_font() ? lvgl_theme->text_font()->font() : &BUILTIN_TEXT_FONT;

        live_cam_overlay_ = lv_obj_create(lv_screen_active());
        lv_obj_set_size(live_cam_overlay_, width_, height_);
        lv_obj_set_pos(live_cam_overlay_, 0, 0);
        lv_obj_set_style_pad_all(live_cam_overlay_, 0, 0);
        lv_obj_set_style_border_width(live_cam_overlay_, 0, 0);
        lv_obj_set_style_radius(live_cam_overlay_, 0, 0);
        lv_obj_set_style_bg_color(live_cam_overlay_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(live_cam_overlay_, LV_OPA_COVER, 0);
        lv_obj_remove_flag(live_cam_overlay_, LV_OBJ_FLAG_SCROLLABLE);

        live_cam_img_ = lv_image_create(live_cam_overlay_);
        lv_obj_set_size(live_cam_img_, width_, height_);
        lv_obj_center(live_cam_img_);
        lv_image_set_src(live_cam_img_, &live_cam_dsc_[0]);

        // Centered cyan focus reticle
        lv_obj_t* reticle = lv_obj_create(live_cam_overlay_);
        lv_obj_set_size(reticle, 110, 110);
        lv_obj_center(reticle);
        lv_obj_set_style_bg_opa(reticle, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(reticle, 2, 0);
        lv_obj_set_style_border_color(reticle, lv_color_hex(0x00E5FF), 0);
        lv_obj_set_style_border_opa(reticle, 140, 0);
        lv_obj_set_style_radius(reticle, 10, 0);
        lv_obj_remove_flag(reticle, LV_OBJ_FLAG_SCROLLABLE);

        // Top mode pill
        lv_obj_t* top_pill = lv_obj_create(live_cam_overlay_);
        lv_obj_set_size(top_pill, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_align(top_pill, LV_ALIGN_TOP_MID, 0, 6);
        lv_obj_set_style_bg_color(top_pill, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(top_pill, 150, 0);
        lv_obj_set_style_border_width(top_pill, 1, 0);
        lv_obj_set_style_border_color(top_pill, lv_color_hex(0x00E5FF), 0);
        lv_obj_set_style_border_opa(top_pill, 160, 0);
        lv_obj_set_style_radius(top_pill, 8, 0);
        lv_obj_set_style_pad_hor(top_pill, 10, 0);
        lv_obj_set_style_pad_ver(top_pill, 4, 0);
        lv_obj_remove_flag(top_pill, LV_OBJ_FLAG_SCROLLABLE);

        live_cam_banner_label_ = lv_label_create(top_pill);
        lv_obj_set_style_text_color(live_cam_banner_label_, lv_color_white(), 0);
        lv_obj_set_style_text_font(live_cam_banner_label_, font, 0);

        // Bottom hint pill
        lv_obj_t* bot_pill = lv_obj_create(live_cam_overlay_);
        lv_obj_set_size(bot_pill, width_ - 16, LV_SIZE_CONTENT);
        lv_obj_align(bot_pill, LV_ALIGN_BOTTOM_MID, 0, -6);
        lv_obj_set_style_bg_color(bot_pill, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(bot_pill, 150, 0);
        lv_obj_set_style_border_width(bot_pill, 0, 0);
        lv_obj_set_style_radius(bot_pill, 8, 0);
        lv_obj_set_style_pad_hor(bot_pill, 8, 0);
        lv_obj_set_style_pad_ver(bot_pill, 4, 0);
        lv_obj_remove_flag(bot_pill, LV_OBJ_FLAG_SCROLLABLE);

        live_cam_hint_label_ = lv_label_create(bot_pill);
        lv_obj_set_width(live_cam_hint_label_, width_ - 32);
        lv_obj_set_style_text_align(live_cam_hint_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(live_cam_hint_label_, lv_color_white(), 0);
        lv_obj_set_style_text_font(live_cam_hint_label_, font, 0);
        lv_label_set_long_mode(live_cam_hint_label_, LV_LABEL_LONG_SCROLL_CIRCULAR);
    }

    if (live_cam_banner_label_ != nullptr && banner_text != nullptr) {
        lv_label_set_text(live_cam_banner_label_, banner_text);
    }
    if (live_cam_hint_label_ != nullptr && hint_text != nullptr) {
        lv_label_set_text(live_cam_hint_label_, hint_text);
    }

    if (gif_controller_) {
        gif_controller_->Pause();
    }
    if (board_overlay_ != nullptr) {
        lv_obj_add_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (pc_monitor_overlay_ != nullptr) {
        lv_obj_add_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_remove_flag(live_cam_overlay_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(live_cam_overlay_);
    live_cam_active_ = true;
    return true;
}

void LcdDisplay::UpdateLiveCameraFrame(const std::function<bool(uint16_t* dst, int w, int h)>& filler) {
    if (!live_cam_active_.load() || !filler) {
        return;
    }
    int next = 1 - live_cam_active_buf_;
    if (live_cam_buf_[next] == nullptr) {
        return;
    }
    if (!filler(live_cam_buf_[next], width_, height_)) {
        return;
    }

    DisplayLockGuard lock(this);
    if (!live_cam_active_.load() || live_cam_img_ == nullptr) {
        return;
    }
    live_cam_active_buf_ = next;
    lv_image_set_src(live_cam_img_, &live_cam_dsc_[next]);
    lv_obj_invalidate(live_cam_img_);
}

void LcdDisplay::SetLiveCameraBanner(const char* banner_text, const char* hint_text) {
    DisplayLockGuard lock(this);
    if (live_cam_banner_label_ != nullptr && banner_text != nullptr) {
        lv_label_set_text(live_cam_banner_label_, banner_text);
    }
    if (live_cam_hint_label_ != nullptr && hint_text != nullptr) {
        lv_label_set_text(live_cam_hint_label_, hint_text);
    }
}

void LcdDisplay::StopLiveCameraView() {
    live_cam_active_ = false;
    DisplayLockGuard lock(this);
    if (live_cam_overlay_ != nullptr) {
        lv_obj_add_flag(live_cam_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    bool preview_hidden =
        (preview_image_ == nullptr) || lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN);
    if (preview_hidden) {
        if (emotion_uses_image_ &&
            (emotion_phase_ == EmotionPhase::kIn || emotion_phase_ == EmotionPhase::kOut) &&
            !target_emotion_.empty()) {
            current_emotion_ = target_emotion_;
            if (PlayGifAssetLocked(target_emotion_, false, ++emotion_seq_)) {
                emotion_phase_ = EmotionPhase::kLoop;
            }
        } else if (emotion_uses_image_ && gif_controller_ && !gif_controller_->IsPlaying()) {
            gif_controller_->Resume();
        }
        if (emoji_image_ != nullptr) {
            lv_obj_invalidate(emoji_image_);
        }
        BoardMode bm = board_mode_.load();
        if (bm == BoardMode::kPcMonitor) {
            if (pc_monitor_overlay_ != nullptr) {
                lv_obj_remove_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (bm != BoardMode::kNone && board_overlay_ != nullptr) {
            lv_obj_remove_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
        }
    }
}

void LcdDisplay::SetChatMessage(const char* role, const char* content) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetChatMessage('%s', '%s') called before SetupUI() - message will be lost!",
                 role, content);
    }
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG,
                     "SetChatMessage('%s', '%s') failed: chat_message_label_ is nullptr (SetupUI() "
                     "was called but label not created)",
                     role, content);
        }
        return;
    }
    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, content);
    // Show bottom_bar_ only when there is content and subtitle is not globally hidden
    if (bottom_bar_ != nullptr) {
        if (hide_subtitle_ || content == nullptr || content[0] == '\0') {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        }
    }
#if CONFIG_USE_MULTILINE_CHAT_MESSAGE
    // Re-align bottom_bar_ after text change so it stays anchored to the bottom
    // as its height adapts to the wrapped content.
    if (bottom_bar_ != nullptr) {
        lv_obj_align(bottom_bar_, LV_ALIGN_BOTTOM_MID, 0, 0);
    }
#endif
}

void LcdDisplay::RemoveChatMessage(const char* role, const char* content) {
    DisplayLockGuard lock(this);
    if (chat_message_label_ == nullptr || content == nullptr ||
        strcmp(lv_label_get_text(chat_message_label_), content) != 0) {
        return;
    }
    // The classic layout has one text slot and does not distinguish message roles.
    lv_anim_delete(chat_message_label_, nullptr);
    lv_label_set_text(chat_message_label_, "");
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}

void LcdDisplay::ClearChatMessages() {
    DisplayLockGuard lock(this);
    // In non-wechat mode, just clear the chat message label and hide the bar
    if (chat_message_label_ != nullptr) {
        lv_label_set_text(chat_message_label_, "");
    }
    if (bottom_bar_ != nullptr) {
        lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
    }
}
#endif

namespace {

struct EmotionAsyncCtx {
    LcdDisplay* display;
    uint32_t seq;
    std::shared_ptr<std::atomic<bool>> alive;
};

std::string NormalizeEmotionName(const char* raw, EmojiCollection* collection) {
    if (raw == nullptr || raw[0] == '\0' || collection == nullptr) {
        return raw ? std::string(raw) : std::string();
    }
    if (collection->GetEmojiImage(raw) != nullptr) {
        return raw;
    }

    auto has = [collection](const char* candidate) {
        return collection->GetEmojiImage(candidate) != nullptr;
    };

    if ((strcmp(raw, "laughing") == 0 || strcmp(raw, "funny") == 0 ||
         strcmp(raw, "excited") == 0 || strcmp(raw, "wink") == 0 ||
         strcmp(raw, "cool") == 0 || strcmp(raw, "confident") == 0 ||
         strcmp(raw, "delicious") == 0 || strcmp(raw, "relaxed") == 0) &&
        has("happy")) {
        return "happy";
    }
    if ((strcmp(raw, "kissy") == 0 || strcmp(raw, "silly") == 0) && has("loving")) {
        return "loving";
    }
    if ((strcmp(raw, "shy") == 0 || strcmp(raw, "surprised") == 0 ||
         strcmp(raw, "shocked") == 0) &&
        has("embarrassed")) {
        return "embarrassed";
    }
    if ((strcmp(raw, "disappointed") == 0 || strcmp(raw, "crying") == 0) && has("sad")) {
        return "sad";
    }
    if (strcmp(raw, "annoyed") == 0 && has("angry")) {
        return "angry";
    }
    if (strcmp(raw, "tired") == 0 && has("sleepy")) {
        return "sleepy";
    }
    if ((strcmp(raw, "confused") == 0 || strcmp(raw, "curious") == 0) && has("thinking")) {
        return "thinking";
    }
    if (strcmp(raw, "robot_2") == 0 && has("neutral")) {
        return "neutral";
    }
    return raw;
}

}  // namespace

bool LcdDisplay::PlayGifAssetLocked(const std::string& asset_name, bool play_once, uint32_t seq) {
    auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
    auto image = emoji_collection != nullptr ? emoji_collection->GetEmojiImage(asset_name.c_str())
                                             : nullptr;
    if (image == nullptr) {
        return false;
    }

    if (gif_controller_) {
        gif_controller_->Stop(false);
        if (emoji_image_ != nullptr) {
            lv_image_set_src(emoji_image_, nullptr);
        }
        gif_controller_.reset();
    }

    if (image->IsGif()) {
        gif_controller_ = std::make_unique<LvglGif>(image->image_dsc());
        if (gif_controller_->IsLoaded()) {
            gif_controller_->SetFrameCallback([this]() {
                if (!gif_controller_ || !emoji_image_) {
                    return;
                }
                lv_area_t coords;
                lv_obj_get_coords(emoji_image_, &coords);
                int32_t fx = 0, fy = 0, fw = 0, fh = 0;
                gif_controller_->GetLastFrameArea(fx, fy, fw, fh);
                if (fw > 0 && fh > 0) {
                    lv_area_t dirty;
                    dirty.x1 = coords.x1 + fx;
                    dirty.y1 = coords.y1 + fy;
                    dirty.x2 = coords.x1 + fx + fw - 1;
                    dirty.y2 = coords.y1 + fy + fh - 1;
                    lv_obj_invalidate_area(emoji_image_, &dirty);
                } else {
                    lv_obj_invalidate(emoji_image_);
                }
            });
            if (play_once) {
                gif_controller_->SetLoopCount(1);
                auto alive = alive_token_;
                gif_controller_->SetCompleteCallback([this, seq, alive]() {
                    auto* ctx = new EmotionAsyncCtx{this, seq, alive};
                    lv_async_call(
                        [](void* arg) {
                            auto* ctx = static_cast<EmotionAsyncCtx*>(arg);
                            if (ctx->alive && ctx->alive->load()) {
                                ctx->display->AdvanceEmotionPhase(ctx->seq);
                            }
                            delete ctx;
                        },
                        ctx);
                });
            }
            bool cam_or_preview =
                live_cam_active_.load() ||
                (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
            lv_image_set_src(emoji_image_, gif_controller_->image_dsc());
            emotion_uses_image_ = true;
            if (!cam_or_preview) {
                gif_controller_->Start();
                ShowEmotion();
            }
            return true;
        }
        ESP_LOGE(TAG, "Failed to load GIF asset: %s", asset_name.c_str());
        gif_controller_.reset();
        emotion_uses_image_ = false;
        ShowEmotion();
        return false;
    }

    lv_image_set_src(emoji_image_, image->image_dsc());
    emotion_uses_image_ = true;
    ShowEmotion();
    return true;
}

void LcdDisplay::AdvanceEmotionPhase(uint32_t seq) {
    DisplayLockGuard lock(this);
    if ((alive_token_ && !alive_token_->load()) || seq != emotion_seq_) {
        return;
    }

    auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
    if (emoji_collection == nullptr || target_emotion_.empty()) {
        return;
    }

    if (emotion_phase_ == EmotionPhase::kOut) {
        current_emotion_ = target_emotion_;
        std::string in_name = target_emotion_ + "_in";
        if (emoji_collection->GetEmojiImage(in_name.c_str()) != nullptr &&
            PlayGifAssetLocked(in_name, true, seq)) {
            emotion_phase_ = EmotionPhase::kIn;
            return;
        }
        if (PlayGifAssetLocked(target_emotion_, false, seq)) {
            emotion_phase_ = EmotionPhase::kLoop;
        }
    } else if (emotion_phase_ == EmotionPhase::kIn) {
        current_emotion_ = target_emotion_;
        if (PlayGifAssetLocked(target_emotion_, false, seq)) {
            emotion_phase_ = EmotionPhase::kLoop;
        }
    }
}

bool LcdDisplay::SetEmotion(const char* emotion) {
    if (!setup_ui_called_) {
        ESP_LOGW(TAG, "SetEmotion('%s') called before SetupUI() - emotion will not be displayed!",
                 emotion);
    }
    if (emoji_image_ == nullptr) {
        if (setup_ui_called_) {
            ESP_LOGW(TAG,
                     "SetEmotion('%s') failed: emoji_image_ is nullptr (SetupUI() was called but "
                     "emoji image not created)",
                     emotion);
        }
        return false;
    }
    if (board_mode_.load() != BoardMode::kNone) {
        return true;
    }

    auto emoji_collection = static_cast<LvglTheme*>(current_theme_)->emoji_collection();
    std::string normalized = NormalizeEmotionName(emotion, emoji_collection.get());
    auto image =
        emoji_collection != nullptr ? emoji_collection->GetEmojiImage(normalized.c_str()) : nullptr;
    if (image == nullptr) {
        auto lvgl_theme = static_cast<LvglTheme*>(current_theme_);
        const char* utf8 = noto_emoji_get_utf8(emotion);
        const lv_font_t* emotion_font = lvgl_theme->emoji_font()->font();
        if (utf8 == nullptr) {
            utf8 = material_symbols_get_utf8(emotion);
            emotion_font = lvgl_theme->large_icon_font()->font();
        }
        if (utf8 == nullptr || emoji_label_ == nullptr) {
            // No image and no glyph for this name: nothing was shown for the request.
            return false;
        }
        DisplayLockGuard lock(this);
        ++emotion_seq_;
        emotion_phase_ = EmotionPhase::kNone;
        current_emotion_.clear();
        target_emotion_.clear();
        if (gif_controller_) {
            gif_controller_->Stop();
            gif_controller_.reset();
        }
        lv_obj_set_style_text_font(emoji_label_, emotion_font, 0);
        lv_label_set_text(emoji_label_, utf8);
        emotion_uses_image_ = false;
        ShowEmotion();
        return true;
    }

    DisplayLockGuard lock(this);
    if (normalized == "greeting" && current_emotion_ == "greeting" &&
        emotion_phase_ == EmotionPhase::kIn && emotion_uses_image_) {
        return true;
    }
    if (normalized == target_emotion_ &&
        (emotion_phase_ == EmotionPhase::kIn || emotion_phase_ == EmotionPhase::kLoop) &&
        emotion_uses_image_) {
        return true;
    }

    const uint32_t seq = ++emotion_seq_;
    if (normalized == "greeting") {
        current_emotion_ = "greeting";
        target_emotion_ = "neutral";
        bool shown = PlayGifAssetLocked("greeting", true, seq);
        if (shown) {
            emotion_phase_ = EmotionPhase::kIn;
        }
        return shown;
    }
    std::string prev_emotion = current_emotion_;
    EmotionPhase prev_phase = emotion_phase_;
    target_emotion_ = normalized;

    bool shown = false;
    if (prev_phase == EmotionPhase::kLoop && !prev_emotion.empty() &&
        prev_emotion != target_emotion_) {
        std::string out_name = prev_emotion + "_out";
        if (emoji_collection->GetEmojiImage(out_name.c_str()) != nullptr &&
            PlayGifAssetLocked(out_name, true, seq)) {
            emotion_phase_ = EmotionPhase::kOut;
            shown = true;
        }
    }

    if (!shown) {
        current_emotion_ = target_emotion_;
        std::string in_name = target_emotion_ + "_in";
        if (emoji_collection->GetEmojiImage(in_name.c_str()) != nullptr &&
            PlayGifAssetLocked(in_name, true, seq)) {
            emotion_phase_ = EmotionPhase::kIn;
            shown = true;
        } else if (PlayGifAssetLocked(target_emotion_, false, seq)) {
            emotion_phase_ = EmotionPhase::kLoop;
            shown = true;
        }
    }

#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    // In WeChat message style, if emotion is neutral, don't display it
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    if (strcmp(emotion, "neutral") == 0 && child_count > 0) {
        // Keep the descriptor alive so clearing the last bubble can show it again.
        if (gif_controller_) {
            gif_controller_->Pause();
        }

        lv_obj_add_flag(emoji_image_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(emoji_label_, LV_OBJ_FLAG_HIDDEN);
    }
#endif
    return shown;
}

void LcdDisplay::SetTheme(Theme* theme) {
    DisplayLockGuard lock(this);

    auto lvgl_theme = static_cast<LvglTheme*>(theme);

    // Get the active screen
    lv_obj_t* screen = lv_screen_active();

    // Set font
    auto text_font = lvgl_theme->text_font()->font();
    auto icon_font = lvgl_theme->icon_font()->font();
    auto large_icon_font = lvgl_theme->large_icon_font()->font();

    if (text_font->line_height >= 40) {
        lv_obj_set_style_text_font(mute_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, large_icon_font, 0);
        lv_obj_set_style_text_font(network_label_, large_icon_font, 0);
    } else {
        lv_obj_set_style_text_font(mute_label_, icon_font, 0);
        lv_obj_set_style_text_font(battery_label_, icon_font, 0);
        lv_obj_set_style_text_font(network_label_, icon_font, 0);
    }

    // Set parent text color
    lv_obj_set_style_text_font(screen, text_font, 0);
    if (clock_label_ != nullptr) {
        lv_obj_set_style_text_font(clock_label_, text_font, 0);
    }
    if (board_sub_label_ != nullptr) {
        lv_obj_set_style_text_font(board_sub_label_, text_font, 0);
    }
    if (board_note_title_label_ != nullptr) {
        lv_obj_set_style_text_font(board_note_title_label_, text_font, 0);
    }
    if (board_note_body_label_ != nullptr) {
        lv_obj_set_style_text_font(board_note_body_label_, text_font, 0);
    }
    for (int i = 0; i < 4; i++) {
        if (pc_metric_name_[i] != nullptr) {
            lv_obj_set_style_text_font(pc_metric_name_[i], text_font, 0);
        }
        if (pc_metric_val_[i] != nullptr) {
            lv_obj_set_style_text_font(pc_metric_val_[i], text_font, 0);
        }
    }
    if (pc_net_down_label_ != nullptr) {
        lv_obj_set_style_text_font(pc_net_down_label_, text_font, 0);
    }
    if (pc_net_up_label_ != nullptr) {
        lv_obj_set_style_text_font(pc_net_up_label_, text_font, 0);
    }
    if (pc_offline_label_ != nullptr) {
        lv_obj_set_style_text_font(pc_offline_label_, text_font, 0);
    }
    if (live_cam_banner_label_ != nullptr) {
        lv_obj_set_style_text_font(live_cam_banner_label_, text_font, 0);
    }
    if (live_cam_hint_label_ != nullptr) {
        lv_obj_set_style_text_font(live_cam_hint_label_, text_font, 0);
    }

    if (status_dot_ != nullptr) {
        // Option A layout: always pure black background, no white top strip, crisp white corner HUD
        lv_obj_set_style_text_color(screen, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), 0);
        lv_obj_set_style_bg_image_src(container_, nullptr, 0);
        lv_obj_set_style_bg_color(container_, lv_color_hex(0x000000), 0);
        if (top_bar_ != nullptr) {
            lv_obj_set_style_bg_opa(top_bar_, LV_OPA_TRANSP, 0);
        }
        lv_obj_set_style_text_color(network_label_, lv_color_hex(0xFFFFFF), 0);
        if (clock_label_ != nullptr) {
            lv_obj_set_style_text_color(clock_label_, lv_color_hex(0xFFFFFF), 0);
        }
        lv_obj_set_style_text_color(status_label_, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(notification_label_, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(mute_label_, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(battery_label_, lv_color_hex(0xFFFFFF), 0);
        lv_obj_set_style_text_color(emoji_label_, lv_color_hex(0xFFFFFF), 0);
    } else {
        lv_obj_set_style_text_color(screen, lvgl_theme->text_color(), 0);

        // Set background image
        if (lvgl_theme->background_image() != nullptr) {
            lv_obj_set_style_bg_image_src(container_, lvgl_theme->background_image()->image_dsc(), 0);
        } else {
            lv_obj_set_style_bg_image_src(container_, nullptr, 0);
            lv_obj_set_style_bg_color(container_, lvgl_theme->background_color(), 0);
        }

        // Update top bar background color with 50% opacity
        if (top_bar_ != nullptr) {
            lv_obj_set_style_bg_opa(top_bar_, LV_OPA_50, 0);
            lv_obj_set_style_bg_color(top_bar_, lvgl_theme->background_color(), 0);
        }

        // Update status bar elements
        lv_obj_set_style_text_color(network_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_color(status_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_color(notification_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_color(mute_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_color(battery_label_, lvgl_theme->text_color(), 0);
        lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    }

    // If we have the chat message style, update all message bubbles
#if CONFIG_USE_WECHAT_MESSAGE_STYLE
    // Set content background opacity
    lv_obj_set_style_bg_opa(content_, LV_OPA_TRANSP, 0);

    // Iterate through all children of content (message containers or bubbles)
    uint32_t child_count = lv_obj_get_child_cnt(content_);
    for (uint32_t i = 0; i < child_count; i++) {
        lv_obj_t* obj = lv_obj_get_child(content_, i);
        if (obj == nullptr)
            continue;

        lv_obj_t* bubble = nullptr;

        // Check if this object is a container or bubble
        // If it's a container (user or system message), get its child as bubble
        // If it's a bubble (assistant message), use it directly
        if (lv_obj_get_child_cnt(obj) > 0) {
            // Might be a container, check if it's a user or system message container
            // User and system message containers are transparent
            lv_opa_t bg_opa = lv_obj_get_style_bg_opa(obj, LV_PART_MAIN);
            if (bg_opa == LV_OPA_TRANSP) {
                // This is a user or system message container
                bubble = lv_obj_get_child(obj, 0);
            } else {
                // This might be an assistant message bubble itself
                bubble = obj;
            }
        } else {
            // No child elements, might be other UI elements, skip
            continue;
        }

        if (bubble == nullptr)
            continue;

        // Use saved user data to identify bubble type
        void* bubble_type_ptr = lv_obj_get_user_data(bubble);
        if (bubble_type_ptr != nullptr) {
            const char* bubble_type = static_cast<const char*>(bubble_type_ptr);

            // Apply correct color based on bubble type
            if (strcmp(bubble_type, "user") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->user_bubble_color(), 0);
            } else if (strcmp(bubble_type, "assistant") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->assistant_bubble_color(), 0);
            } else if (strcmp(bubble_type, "system") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->system_bubble_color(), 0);
            } else if (strcmp(bubble_type, "image") == 0) {
                lv_obj_set_style_bg_color(bubble, lvgl_theme->system_bubble_color(), 0);
            }

            // Update border color
            lv_obj_set_style_border_color(bubble, lvgl_theme->border_color(), 0);

            // Update text color for the message
            if (lv_obj_get_child_cnt(bubble) > 0) {
                lv_obj_t* text = lv_obj_get_child(bubble, 0);
                if (text != nullptr) {
                    // Set text color based on bubble type
                    if (strcmp(bubble_type, "system") == 0) {
                        lv_obj_set_style_text_color(text, lvgl_theme->system_text_color(), 0);
                    } else {
                        lv_obj_set_style_text_color(text, lvgl_theme->text_color(), 0);
                    }
                }
            }
        } else {
            ESP_LOGW(TAG, "child[%lu] Bubble type is not found", i);
        }
    }
#else
    // Simple UI mode - just update the main chat message
    if (chat_message_label_ != nullptr) {
        lv_obj_set_style_text_color(chat_message_label_, lvgl_theme->text_color(), 0);
    }

    if (emoji_label_ != nullptr) {
        lv_obj_set_style_text_color(emoji_label_, lvgl_theme->text_color(), 0);
    }

    // Update bottom bar background color with 50% opacity
    if (bottom_bar_ != nullptr) {
        lv_obj_set_style_bg_opa(bottom_bar_, LV_OPA_50, 0);
        lv_obj_set_style_bg_color(bottom_bar_, lvgl_theme->background_color(), 0);
    }
#endif

    // Update low battery popup
    lv_obj_set_style_bg_color(low_battery_popup_, lvgl_theme->low_battery_color(), 0);

    // No errors occurred. Save theme to settings
    Display::SetTheme(lvgl_theme);
}

void LcdDisplay::EnsureClockBoardGifLocked(bool sleeping) {
    if (clock_label_ != nullptr) {
        lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (pc_monitor_overlay_ != nullptr) {
        lv_obj_add_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (sleeping) {
        if (target_emotion_ != "clock_sleep" || !emotion_uses_image_) {
            const uint32_t seq = ++emotion_seq_;
            current_emotion_ = "clock_sleep";
            target_emotion_ = "clock_sleep";
            if (PlayGifAssetLocked("clock_sleep_in", true, seq)) {
                emotion_phase_ = EmotionPhase::kIn;
            } else {
                PlayGifAssetLocked("clock_sleep", false, seq);
                emotion_phase_ = EmotionPhase::kLoop;
            }
        }
    } else if (target_emotion_ == "clock_sleep") {
        const uint32_t seq = ++emotion_seq_;
        current_emotion_ = "clock_sleep";
        target_emotion_ = "clock_board";
        if (PlayGifAssetLocked("clock_sleep_out", true, seq)) {
            emotion_phase_ = EmotionPhase::kOut;
        } else {
            current_emotion_ = "clock_board";
            emotion_phase_ = EmotionPhase::kLoop;
            PlayGifAssetLocked("clock_board", false, seq);
        }
    } else if (target_emotion_ != "clock_board" || !emotion_uses_image_) {
        const uint32_t seq = ++emotion_seq_;
        current_emotion_ = "clock_board";
        target_emotion_ = "clock_board";
        emotion_phase_ = EmotionPhase::kLoop;
        PlayGifAssetLocked("clock_board", false, seq);
    }
    bool cam_or_preview =
        live_cam_active_.load() ||
        (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
    if (board_overlay_ != nullptr && !cam_or_preview) {
        lv_obj_remove_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

void LcdDisplay::EnsurePcMonitorGifLocked() {
    if (clock_label_ != nullptr) {
        lv_obj_add_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
    }
    if (board_overlay_ != nullptr) {
        lv_obj_add_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (target_emotion_ != "pc_monitor" || !emotion_uses_image_) {
        const uint32_t seq = ++emotion_seq_;
        current_emotion_ = "pc_monitor";
        target_emotion_ = "pc_monitor";
        emotion_phase_ = EmotionPhase::kLoop;
        PlayGifAssetLocked("pc_monitor", false, seq);
    }
    bool cam_or_preview =
        live_cam_active_.load() ||
        (preview_image_ != nullptr && !lv_obj_has_flag(preview_image_, LV_OBJ_FLAG_HIDDEN));
    if (pc_monitor_overlay_ != nullptr && !cam_or_preview) {
        lv_obj_remove_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
}

void LcdDisplay::ShowClockBoard(const char* time_text, const char* date_text, bool non_blocking,
                                bool sleeping) {
    if (!setup_ui_called_ || board_overlay_ == nullptr) {
        return;
    }
    if (!Lock(non_blocking ? 50 : 30000)) {
        if (!non_blocking) {
            ESP_LOGE(TAG, "Failed to lock display");
        }
        return;
    }
    struct UnlockGuard {
        LcdDisplay* self;
        ~UnlockGuard() { self->Unlock(); }
    } unlock_guard{this};
    BoardMode prev = board_mode_.exchange(BoardMode::kClock);
    EnsureClockBoardGifLocked(sleeping);

    const char* new_time = time_text ? time_text : "--:--";
    const char* new_date = date_text ? date_text : "";
    if (prev != BoardMode::kClock) {
        lv_obj_remove_flag(board_big_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(board_big_label_, lv_color_hex(0xFF2E93), 0);
        lv_obj_remove_flag(board_sub_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(board_sub_label_, lv_color_hex(0xFF69B4), 0);
        lv_obj_add_flag(board_bar_track_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(board_note_title_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(board_note_body_label_, LV_OBJ_FLAG_HIDDEN);
    }
    const char* cur_time = lv_label_get_text(board_big_label_);
    if (!cur_time || strcmp(cur_time, new_time) != 0) {
        lv_label_set_text(board_big_label_, new_time);
    }
    const char* cur_date = lv_label_get_text(board_sub_label_);
    if (!cur_date || strcmp(cur_date, new_date) != 0) {
        lv_label_set_text(board_sub_label_, new_date);
    }
}

void LcdDisplay::ShowFocusBoard(const char* countdown_text, bool is_break, int progress_permille,
                                bool non_blocking) {
    if (!setup_ui_called_ || board_overlay_ == nullptr) {
        return;
    }
    if (!Lock(non_blocking ? 50 : 30000)) {
        if (!non_blocking) {
            ESP_LOGE(TAG, "Failed to lock display");
        }
        return;
    }
    struct UnlockGuard {
        LcdDisplay* self;
        ~UnlockGuard() { self->Unlock(); }
    } unlock_guard{this};
    BoardMode target = is_break ? BoardMode::kBreak : BoardMode::kFocus;
    BoardMode prev = board_mode_.exchange(target);
    EnsureClockBoardGifLocked();

    const char* new_time = countdown_text ? countdown_text : "00:00";
    if (prev != target) {
        lv_color_t big_col = is_break ? lv_color_hex(0x10B981) : lv_color_hex(0xE11D48);
        lv_color_t sub_col = is_break ? lv_color_hex(0x059669) : lv_color_hex(0xFF2E93);
        lv_color_t track_col = is_break ? lv_color_hex(0xD1FAE5) : lv_color_hex(0xFBCFE8);

        lv_obj_remove_flag(board_big_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(board_big_label_, big_col, 0);

        lv_obj_remove_flag(board_sub_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(board_sub_label_, sub_col, 0);
        lv_label_set_text(board_sub_label_, is_break ? "BREAK" : "FOCUS");

        lv_obj_remove_flag(board_bar_track_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(board_bar_track_, track_col, 0);
        lv_obj_set_style_bg_color(board_bar_fill_, big_col, 0);

        lv_obj_add_flag(board_note_title_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(board_note_body_label_, LV_OBJ_FLAG_HIDDEN);
    }

    const char* cur_time = lv_label_get_text(board_big_label_);
    if (!cur_time || strcmp(cur_time, new_time) != 0) {
        lv_label_set_text(board_big_label_, new_time);
    }
    int clamped = std::clamp(progress_permille, 0, 1000);
    int32_t new_w = (clamped * 104) / 1000;
    if (new_w != lv_obj_get_width(board_bar_fill_)) {
        lv_obj_set_width(board_bar_fill_, new_w);
    }
}

void LcdDisplay::ShowNoteBoard(const char* header_text, const char* body_text) {
    if (!setup_ui_called_ || board_overlay_ == nullptr) {
        return;
    }
    DisplayLockGuard lock(this);
    board_mode_.store(BoardMode::kNote);
    EnsureClockBoardGifLocked();

    lv_obj_add_flag(board_big_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(board_sub_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(board_bar_track_, LV_OBJ_FLAG_HIDDEN);

    lv_obj_remove_flag(board_note_title_label_, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(board_note_title_label_, header_text ? header_text : "GHI CHÚ");

    lv_obj_remove_flag(board_note_body_label_, LV_OBJ_FLAG_HIDDEN);
    lv_label_set_text(board_note_body_label_, body_text ? body_text : "");
}

void LcdDisplay::ShowPcMonitorBoard(const PcMonitorStats& stats, bool non_blocking) {
    if (!setup_ui_called_ || pc_monitor_overlay_ == nullptr) {
        return;
    }
    if (!Lock(non_blocking ? 50 : 30000)) {
        if (!non_blocking) {
            ESP_LOGE(TAG, "Failed to lock display");
        }
        return;
    }
    struct UnlockGuard {
        LcdDisplay* self;
        ~UnlockGuard() { self->Unlock(); }
    } unlock_guard{this};
    board_mode_.store(BoardMode::kPcMonitor);
    EnsurePcMonitorGifLocked();

    if (!stats.online) {
        for (int i = 0; i < 4; i++) {
            if (pc_metric_name_[i] != nullptr) {
                lv_obj_add_flag(pc_metric_name_[i], LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_add_flag(lv_obj_get_parent(pc_metric_bar_fill_[i]), LV_OBJ_FLAG_HIDDEN);
            lv_obj_add_flag(pc_metric_val_[i], LV_OBJ_FLAG_HIDDEN);
        }
        lv_obj_add_flag(pc_net_down_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(pc_net_up_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(pc_offline_label_, LV_OBJ_FLAG_HIDDEN);
        return;
    }

    lv_obj_add_flag(pc_offline_label_, LV_OBJ_FLAG_HIDDEN);
    char cpu_str[12], ram_str[12], disk_str[12];
    snprintf(cpu_str, sizeof(cpu_str), "%d%%", std::clamp(stats.cpu_pct, 0, 100));
    snprintf(ram_str, sizeof(ram_str), "%d%%", std::clamp(stats.ram_pct, 0, 100));
    snprintf(disk_str, sizeof(disk_str), "%d%%", std::clamp(stats.disk_pct, 0, 100));

    const char* vals[4] = {cpu_str, ram_str, disk_str, stats.metric4_val.c_str()};
    int pcts[4] = {
        std::clamp(stats.cpu_pct, 0, 100),
        std::clamp(stats.ram_pct, 0, 100),
        std::clamp(stats.disk_pct, 0, 100),
        std::clamp(stats.metric4_pct, 0, 100),
    };
    bool warns[4] = {
        stats.cpu_pct >= 85,
        stats.ram_pct >= 85,
        stats.disk_pct >= 85,
        stats.metric4_warn,
    };

    if (pc_metric_name_[3] != nullptr) {
        if (stats.metric4_label == "Temp") {
            lv_obj_add_flag(pc_metric_name_[3], LV_OBJ_FLAG_HIDDEN);
        } else {
            const char* cur_name = lv_label_get_text(pc_metric_name_[3]);
            if (!cur_name || strcmp(cur_name, stats.metric4_label.c_str()) != 0) {
                lv_label_set_text(pc_metric_name_[3], stats.metric4_label.c_str());
            }
            lv_obj_remove_flag(pc_metric_name_[3], LV_OBJ_FLAG_HIDDEN);
        }
    }

    for (int i = 0; i < 4; i++) {
        lv_obj_remove_flag(lv_obj_get_parent(pc_metric_bar_fill_[i]), LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(pc_metric_val_[i], LV_OBJ_FLAG_HIDDEN);

        const char* cur_val = lv_label_get_text(pc_metric_val_[i]);
        if (!cur_val || strcmp(cur_val, vals[i]) != 0) {
            lv_label_set_text(pc_metric_val_[i], vals[i]);
        }
        int32_t new_w = pcts[i];
        if (new_w != lv_obj_get_width(pc_metric_bar_fill_[i])) {
            lv_obj_set_width(pc_metric_bar_fill_[i], new_w);
        }
        lv_obj_set_style_bg_color(pc_metric_bar_fill_[i],
                                  warns[i] ? lv_color_hex(0xE11D48) : lv_color_hex(0xEC4899), 0);
    }

    lv_obj_remove_flag(pc_net_down_label_, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(pc_net_up_label_, LV_OBJ_FLAG_HIDDEN);
    const char* cur_d = lv_label_get_text(pc_net_down_label_);
    if (!cur_d || strcmp(cur_d, stats.net_down_text.c_str()) != 0) {
        lv_label_set_text(pc_net_down_label_, stats.net_down_text.c_str());
    }
    const char* cur_u = lv_label_get_text(pc_net_up_label_);
    if (!cur_u || strcmp(cur_u, stats.net_up_text.c_str()) != 0) {
        lv_label_set_text(pc_net_up_label_, stats.net_up_text.c_str());
    }
}

void LcdDisplay::HideBoard(bool restore_neutral) {
    DisplayLockGuard lock(this);
    if (board_mode_.load() == BoardMode::kNone && !restore_neutral) {
        return;
    }
    board_mode_.store(BoardMode::kNone);
    if (board_overlay_ != nullptr) {
        lv_obj_add_flag(board_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (pc_monitor_overlay_ != nullptr) {
        lv_obj_add_flag(pc_monitor_overlay_, LV_OBJ_FLAG_HIDDEN);
    }
    if (clock_label_ != nullptr) {
        lv_obj_remove_flag(clock_label_, LV_OBJ_FLAG_HIDDEN);
        last_displayed_clock_min_ = -1;
    }
    if (restore_neutral && emoji_image_ != nullptr) {
        const uint32_t seq = ++emotion_seq_;
        if (target_emotion_ == "clock_sleep") {
            current_emotion_ = "clock_sleep";
            target_emotion_ = "neutral";
            if (PlayGifAssetLocked("clock_sleep_out", true, seq)) {
                emotion_phase_ = EmotionPhase::kOut;
                return;
            }
        }
        current_emotion_ = "neutral";
        target_emotion_ = "neutral";
        emotion_phase_ = EmotionPhase::kLoop;
        PlayGifAssetLocked("neutral", false, seq);
    }
}

void LcdDisplay::SetHideSubtitle(bool hide) {
    DisplayLockGuard lock(this);
    hide_subtitle_ = hide;

    // Immediately update UI visibility based on the setting
    if (bottom_bar_ != nullptr) {
        if (hide) {
            lv_obj_add_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
        } else {
            // Only show if there is actual content to display
            const char* text =
                (chat_message_label_ != nullptr) ? lv_label_get_text(chat_message_label_) : nullptr;
            if (text != nullptr && text[0] != '\0') {
                lv_obj_remove_flag(bottom_bar_, LV_OBJ_FLAG_HIDDEN);
            }
        }
    }
}
