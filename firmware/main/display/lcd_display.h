#ifndef LCD_DISPLAY_H
#define LCD_DISPLAY_H

#include "gif/lvgl_gif.h"
#include "lvgl_display.h"

#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <atomic>
#include <functional>
#include <memory>
#include <string>

#define PREVIEW_IMAGE_DURATION_MS 5000

class LcdDisplay : public LvglDisplay {
protected:
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;

    lv_draw_buf_t draw_buf_;
    lv_obj_t* top_bar_ = nullptr;
    lv_obj_t* status_bar_ = nullptr;
    lv_obj_t* content_ = nullptr;
    lv_obj_t* container_ = nullptr;
    lv_obj_t* side_bar_ = nullptr;
    lv_obj_t* bottom_bar_ = nullptr;
    lv_obj_t* preview_image_ = nullptr;
    lv_obj_t* emoji_label_ = nullptr;
    lv_obj_t* emoji_image_ = nullptr;
    std::unique_ptr<LvglGif> gif_controller_ = nullptr;
    bool emotion_uses_image_ = false;
    lv_obj_t* emoji_box_ = nullptr;
    lv_obj_t* chat_message_label_ = nullptr;
    esp_timer_handle_t preview_timer_ = nullptr;
    std::unique_ptr<LvglImage> preview_image_cached_ = nullptr;
    bool hide_subtitle_ = false;  // Control whether to hide chat messages/subtitles

    enum class EmotionPhase {
        kNone,
        kOut,
        kIn,
        kLoop,
    };
    EmotionPhase emotion_phase_ = EmotionPhase::kNone;
    std::string current_emotion_;
    std::string target_emotion_;
    uint32_t emotion_seq_ = 0;
    std::shared_ptr<std::atomic<bool>> alive_token_ = std::make_shared<std::atomic<bool>>(true);

    bool PlayGifAssetLocked(const std::string& asset_name, bool play_once, uint32_t seq);
    void AdvanceEmotionPhase(uint32_t seq);

    lv_obj_t* live_cam_overlay_ = nullptr;
    lv_obj_t* live_cam_img_ = nullptr;
    lv_obj_t* live_cam_banner_label_ = nullptr;
    lv_obj_t* live_cam_hint_label_ = nullptr;
    uint16_t* live_cam_buf_[2] = {nullptr, nullptr};
    lv_img_dsc_t live_cam_dsc_[2] = {};
    int live_cam_active_buf_ = 0;
    std::atomic<bool> live_cam_active_{false};

public:
    enum class BoardMode {
        kNone,
        kClock,
        kFocus,
        kBreak,
        kNote,
        kPcMonitor,
    };

    struct PcMonitorStats {
        bool online = false;
        int cpu_pct = 0;
        int ram_pct = 0;
        int disk_pct = 0;
        int metric4_pct = 0;
        bool metric4_warn = false;
        std::string metric4_label = "Temp";
        std::string metric4_val = "--";
        std::string net_down_text = "0 KB/s";
        std::string net_up_text = "0 KB/s";
    };

protected:
    std::atomic<BoardMode> board_mode_{BoardMode::kNone};
    lv_obj_t* board_overlay_ = nullptr;
    lv_obj_t* board_big_label_ = nullptr;
    lv_obj_t* board_sub_label_ = nullptr;
    lv_obj_t* board_bar_track_ = nullptr;
    lv_obj_t* board_bar_fill_ = nullptr;
    lv_obj_t* board_note_title_label_ = nullptr;
    lv_obj_t* board_note_body_label_ = nullptr;
    lv_obj_t* pc_monitor_overlay_ = nullptr;
    lv_obj_t* pc_metric_name_[4] = {};
    lv_obj_t* pc_metric_bar_fill_[4] = {};
    lv_obj_t* pc_metric_val_[4] = {};
    lv_obj_t* pc_net_down_label_ = nullptr;
    lv_obj_t* pc_net_up_label_ = nullptr;
    lv_obj_t* pc_offline_label_ = nullptr;
    void EnsureClockBoardGifLocked(bool sleeping = false);
    void EnsurePcMonitorGifLocked();

    void InitializeLcdThemes();
    void ShowEmotion();
    virtual bool Lock(int timeout_ms = 0) override;
    virtual void Unlock() override;

protected:
    // Add protected constructor
    LcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
               int height);

public:
    ~LcdDisplay();
    virtual bool SetEmotion(const char* emotion) override;
    virtual void SetChatMessage(const char* role, const char* content) override;
    virtual void RemoveChatMessage(const char* role, const char* content) override;
    virtual void ClearChatMessages() override;
    virtual void SetPreviewImage(std::unique_ptr<LvglImage> image) override;
    virtual void SetupUI() override;
    // Add theme switching function
    virtual void SetTheme(Theme* theme) override;

    // Set whether to hide chat messages/subtitles
    virtual void SetHideSubtitle(bool hide) override;

    bool StartLiveCameraView(const char* banner_text, const char* hint_text);
    void UpdateLiveCameraFrame(const std::function<bool(uint16_t* dst, int w, int h)>& filler);
    void SetLiveCameraBanner(const char* banner_text, const char* hint_text);
    void StopLiveCameraView();
    bool IsLiveCameraViewActive() const { return live_cam_active_.load(); }

    void ShowClockBoard(const char* time_text, const char* date_text, bool non_blocking = false,
                        bool sleeping = false);
    void ShowFocusBoard(const char* countdown_text, bool is_break, int progress_permille,
                        bool non_blocking = false);
    void ShowNoteBoard(const char* header_text, const char* body_text);
    void ShowPcMonitorBoard(const PcMonitorStats& stats, bool non_blocking = false);
    void HideBoard(bool restore_neutral = false);
    bool IsBoardVisible() const { return board_mode_.load() != BoardMode::kNone; }
};

// SPI LCD display
class SpiLcdDisplay : public LcdDisplay {
public:
    SpiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                  int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                  bool swap_xy);
};

// RGB LCD display
class RgbLcdDisplay : public LcdDisplay {
public:
    RgbLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                  int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                  bool swap_xy);
};

// MIPI LCD display
class MipiLcdDisplay : public LcdDisplay {
public:
    MipiLcdDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width,
                   int height, int offset_x, int offset_y, bool mirror_x, bool mirror_y,
                   bool swap_xy);
};

#endif  // LCD_DISPLAY_H
