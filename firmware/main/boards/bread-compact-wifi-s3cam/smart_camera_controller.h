#pragma once

#include <atomic>
#include <ctime>
#include <mutex>
#include <string>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "lcd_display.h"

class Esp32Camera;

enum class CameraMode {
    kNormal,
    kQuickScan,
    kVocab,
    kOcr,
};

/**
 * Coordinates live camera viewfinder, quick scan / English vocab mode,
 * OCR/translation/QR reading, Pomodoro posture focus checks,
 * and the Chibi large Clock / Focus / Sticky Note signboard.
 */
class SmartCameraController {
public:
    SmartCameraController(Esp32Camera* camera, LcdDisplay* display);
    ~SmartCameraController();

    void InitializeTools();

    bool OpenViewfinder(CameraMode mode);
    bool OpenViewfinder() { return OpenViewfinder(mode_); }
    void CloseViewfinder();
    void ToggleViewfinder();
    bool IsViewfinderActive() const { return viewfinder_active_.load(); }

    void SetMode(CameraMode mode, int auto_interval_sec, bool open_viewfinder);
    void CycleMode();
    CameraMode GetMode() const { return mode_; }
    void TriggerCaptureAndAnalyze();

    void StartFocus(int work_minutes, int break_minutes = 5, int check_interval_minutes = 5);
    void StopFocus();
    bool IsFocusActive() const { return focus_active_.load(); }
    std::string GetFocusStatusJson() const;

    void SetClockMode(bool enabled);
    bool IsClockMode() const;
    void SetPcMonitorMode(bool enabled);
    bool IsPcMonitorMode() const { return pc_monitor_mode_.load(); }
    std::string SetNote(const std::string& text, const std::string& remind_at = "", int duration_minutes = 0);
    void ClearNote();

    static const char* ModeBanner(CameraMode mode);
    static const char* ModeHint(CameraMode mode);
    static const char* ModeVisionPrompt(CameraMode mode);
    static CameraMode ParseMode(const std::string& mode_str);

private:
    enum class FocusPhase {
        kIdle,
        kFocus,
        kCelebrate,
        kBreak,
    };

    static void ViewfinderTaskEntry(void* arg);
    static void PcMonitorTaskEntry(void* arg);
    static void TickTimerCallback(void* arg);
    void ViewfinderLoop();
    void PcMonitorLoop();
    std::string ResolvePcStatsUrl() const;
    void RestoreNightDimming();
    void OnOneSecondTick();
    void ScheduleBoardRefresh(bool periodic_tick = false);
    void RefreshBoardDisplay(bool non_blocking = false);
    static bool ParseRemindTime(const std::string& raw, time_t now, time_t& out_epoch, std::string& out_label);
    static std::string FormatVietnameseDate(const struct tm* tm_now);

    Esp32Camera* camera_ = nullptr;
    LcdDisplay* display_ = nullptr;

    std::atomic<bool> viewfinder_active_{false};
    TaskHandle_t viewfinder_task_ = nullptr;
    CameraMode mode_ = CameraMode::kNormal;

    int auto_scan_interval_sec_ = 0;
    int auto_scan_countdown_sec_ = 0;

    mutable std::mutex board_mutex_;
    std::atomic<bool> board_refresh_pending_{false};
    std::atomic<bool> board_refresh_force_{false};
    std::atomic<bool> focus_active_{false};
    FocusPhase focus_phase_ = FocusPhase::kIdle;
    int focus_total_sec_ = 0;
    int focus_remaining_sec_ = 0;
    int break_minutes_ = 5;
    bool celebrate_trigger_sent_ = false;
    bool celebrate_saw_speaking_ = false;
    int celebrate_elapsed_sec_ = 0;
    int celebrate_after_speech_sec_ = 0;
    int focus_interval_sec_ = 300;
    int focus_next_check_sec_ = 0;

    bool clock_mode_ = false;
    bool clock_colon_on_ = true;
    int clock_mode_elapsed_sec_ = 0;
    bool clock_sleeping_ = false;
    bool clock_night_dimmed_ = false;
    uint8_t saved_brightness_ = 80;

    std::atomic<bool> pc_monitor_mode_{false};
    TaskHandle_t pc_monitor_task_ = nullptr;
    LcdDisplay::PcMonitorStats pc_stats_;

    bool note_active_ = false;
    std::string note_text_;
    std::string note_remind_label_;
    time_t note_expire_epoch_ = 0;

    esp_timer_handle_t tick_timer_ = nullptr;

    static SmartCameraController* s_instance_;
};
