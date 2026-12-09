#pragma once

#include <atomic>
#include <string>

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

class Esp32Camera;
class LcdDisplay;

enum class CameraMode {
    kNormal,
    kQuickScan,
    kVocab,
    kOcr,
};

/**
 * Coordinates live camera viewfinder, quick scan / English vocab mode,
 * OCR/translation/QR reading, and Pomodoro posture focus checks.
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

    void StartFocus(int work_minutes, int check_interval_minutes);
    void StopFocus();
    bool IsFocusActive() const { return focus_active_.load(); }
    std::string GetFocusStatusJson() const;

    static const char* ModeBanner(CameraMode mode);
    static const char* ModeHint(CameraMode mode);
    static const char* ModeVisionPrompt(CameraMode mode);
    static CameraMode ParseMode(const std::string& mode_str);

private:
    static void ViewfinderTaskEntry(void* arg);
    static void TickTimerCallback(void* arg);
    void ViewfinderLoop();
    void OnOneSecondTick();

    Esp32Camera* camera_ = nullptr;
    LcdDisplay* display_ = nullptr;

    std::atomic<bool> viewfinder_active_{false};
    TaskHandle_t viewfinder_task_ = nullptr;
    CameraMode mode_ = CameraMode::kNormal;

    int auto_scan_interval_sec_ = 0;
    int auto_scan_countdown_sec_ = 0;

    std::atomic<bool> focus_active_{false};
    int focus_remaining_sec_ = 0;
    int focus_interval_sec_ = 300;
    int focus_next_check_sec_ = 0;

    esp_timer_handle_t tick_timer_ = nullptr;

    static SmartCameraController* s_instance_;
};
