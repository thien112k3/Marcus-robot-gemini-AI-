# HANDOFF — Marcus-Robot Gemini Live (`D:\work\gemini server`)

Tài liệu tóm tắt toàn bộ cấu hình phần cứng, firmware, Gemini Live server và checklist kiểm thử để các cuộc trò chuyện sau trong workspace `D:\work\gemini server` có thể làm việc ngay mà không cần đính kèm lại lịch sử cũ.

---

## 1. Tổng quan dự án & Git

- **Workspace gốc**: `D:\work\gemini server`
- **Git remote**: `https://github.com/thien112k3/Marcus-robot-gemini-AI-.git` (nhánh `main`, commit mới nhất `9babc4b`)
- **Kiến trúc tổng thể**:
  - **ESP32-S3-CAM** chạy firmware XiaoZhi v2.6.0 tùy biến (`bread-compact-wifi-s3cam`), bật `CONFIG_GEMINI_PCM_LIVE_MODE=y` truyền **Raw PCM16 không nén Opus**:
    - Thu mic `INMP441`: `16000 Hz`, mono PCM16 → gửi server qua `/ws`.
    - Phát loa `MAX98357A`: `24000 Hz`, mono PCM16, frame `60 ms` (`2880 bytes`) từ server.
  - **Server PC** (`server/app.py` - FastAPI + Uvicorn trên cổng `8000`) làm cầu nối giữa ESP32, **Gemini Multimodal Live API** (`BidiGenerateContent`), **Gemini Vision REST**, **MCP Bridge**, và **Web Control Panel**.
- **Các commit mốc gần nhất**:
  1. `ce1447e` — Baseline: Marcus-Robot Gemini Live server & ESP32-S3-CAM firmware.
  2. `4268754` — Sửa port URL `/vision/explain`, ổn định pacing audio PCM 60ms đơn điệu, sửa khoảng cách transcript.
  3. `8a2874f` — Chống bịa đặt khi phân tích ảnh bằng Gemini 2.5 Flash Vision (`hybrid_flash`) & `TURN_INCLUDES_ALL_INPUT`.
  4. `c504fb9` — Tích hợp 23 GIF Chibi 240×240 cho 9 cảm xúc 3 pha (`in`/`loop`/`out`), ẩn phụ đề màn hình, thêm `emotion_engine.py`.
  5. `b3857da` — Sửa bóng mờ GIF (transparency sentinel index `127`), tối ưu double-buffer/dirty-rect LCD (`16ms`), áp dụng giao diện **Mẫu A** nền đen.
  6. `9babc4b` — Sửa lặp câu trả lời Gemini, sửa lỗi `1007 CONTENT_TYPE_AUDIO` khi gửi chữ lúc mic mở, và thêm vòng đời giữ biểu cảm (`hold: true/false`).

---

## 2. Phần cứng & Sơ đồ chân (`bread-compact-wifi-s3cam`)

- **Bo mạch**: ESP32-S3-CAM (`8 MB PSRAM`, `16 MB Flash`)
- **Màn hình**: ST7789 `240×240` (`SPI3_HOST`, 40 MHz, `CONFIG_LCD_ST7789_240X240=y`, `CONFIG_LV_DEF_REFR_PERIOD=16`)
- **Camera**: OV3660 (`VGA RGB565`, `camera_vflip=true`, `camera_hmirror=false`)
- **Nguồn & Cổng kết nối**: Cấp nguồn trực tiếp qua cáp USB-C cắm vào cổng **`UART / COM`** trên mạch (**không** dùng pin/mạch sạc ngoài, **không** dùng board Bluetooth rời).
- **Cổng Serial / Nạp**: **`COM8`** (`115200` baud đọc log UART; `460800` baud nạp qua `esptool`).
- **Wi-Fi lưu trong NVS**: Mạng `Ngoc Hien` (IP ESP32 thường nhận trong LAN: `192.168.1.210`).

### Bảng đấu nối GPIO (theo `firmware/main/boards/bread-compact-wifi-s3cam/config.h`)

| Thiết bị | Chân trên module | GPIO ESP32-S3 | Ghi chú |
|---|---|---|---|
| **Mic INMP441** *(I2S Simplex)* | `WS` | `GPIO 1` | `VDD = 3.3V`, `GND = GND`, `L/R = GND` (kênh trái) |
| | `SCK` | `GPIO 2` | |
| | `SD` (`DIN`) | `GPIO 42` | |
| **Loa MAX98357A** *(I2S Simplex)* | `DIN` (`DOUT`) | `GPIO 41` | Nguồn dùng chung ray ổn định (tránh sụt áp khi phát lớn) |
| | `BCLK` | `GPIO 14` | |
| | `LRC` (`LRCK`) | `GPIO 46` | |
| **LCD ST7789 240×240** | `MOSI` (`SDA`) | `GPIO 20` | |
| | `CLK` (`SCL`) | `GPIO 19` | |
| | `DC` | `GPIO 47` | |
| | `RST` | `GPIO 21` | |
| | `CS` | `GPIO 45` | |
| | `BL` | `GPIO 48` | |
| **Camera OV3660** | `D0`..`D7` | `11, 9, 8, 10, 12, 18, 17, 16` | Theo thứ tự `D0..D7` |
| | `XCLK` / `PCLK` | `GPIO 15` / `GPIO 13` | `XCLK = 20 MHz` |
| | `VSYNC` / `HREF` | `GPIO 6` / `GPIO 7` | |
| | `SIOC` / `SIOD` | `GPIO 5` / `GPIO 4` | I2C port 0 |
| **Nút BOOT** | Nút trên board | `GPIO 0` | `x1`: Nghe / Ngắt nói / Chụp khi mở cam; `x2`: Bật/tắt Viewfinder; Giữ: Đổi 4 mode cam hoặc tắt Focus |

---

## 3. Gemini Live Server (`port 8000`)

- **Python môi trường**: `C:\Users\nguye\AppData\Local\Programs\Python\Python314\python.exe`
- **Thư mục server**: `D:\work\gemini server\server`
- **Khởi chạy**:
  - Người dùng click: `server/start_server.bat`
  - Hoặc chạy từ terminal *(lưu ý chạy ngoài sandbox để ESP32 LAN & trình duyệt truy cập được)*:
    ```powershell
    Set-Location "D:\work\gemini server\server"
    & "C:\Users\nguye\AppData\Local\Programs\Python\Python314\python.exe" -m uvicorn app:app --host 0.0.0.0 --port 8000
    ```
- **Địa chỉ & Endpoint chính**:
  - Web Dashboard: `http://localhost:8000` (LAN: `http://192.168.1.144:8000`)
  - OTA Firmware Sync: `http://192.168.1.144:8000/ota/` (`GET`/`POST`)
  - WebSocket ESP32: `ws://192.168.1.144:8000/ws`
  - WebSocket Web UI: `ws://127.0.0.1:8000/ws-ui`
  - Vision REST: `POST http://192.168.1.144:8000/vision/explain`
  - REST điều khiển & chẩn đoán: `GET /api/status`, `GET/POST /api/config`, `GET /api/test-key`, `POST /api/chat-text`, `GET /api/latest-image`
- **Cấu hình hiện hành trong `server/config.json`** *(file bí mật, đã nằm trong `.gitignore`, **không** ghi API key vào repo/tài liệu)*:
  - `live_model`: `gemini-2.5-flash-native-audio-preview-12-2025`
  - `vision_model`: `gemini-2.5-flash`
  - `voice_name`: `Puck`
  - `vision_mode`: `hybrid_flash`
  - `audio_gain`: `0.75`
  - `silence_duration_ms`: `350`
  - `prefix_padding_ms`: `120`
  - `idle_timeout_sec`: `90`
  - `port`: `8000`
- **Các module chính**:
  - `server/app.py`: FastAPI endpoints, `DeviceSession`, `UIHub`, pacer PCM 60ms (`2880` bytes), watchdog idle, tự reconnect Gemini khi gặp `1006`/`1007`/`1011`.
  - `server/gemini_live.py`: WebSocket `BidiGenerateContent`, `send_audio_pcm16()`, `send_client_text()` (tự gửi `audioStreamEnd` trước `realtimeInput.text`), `analyze_image_rest()`.
  - `server/emotion_engine.py`: Khai báo tool `set_robot_emotion(emotion, hold)`, `classify_emotion()`, `is_hold_emotion_request()`, `is_release_emotion_request()`, `dedupe_transcript_append()`, `dedupe_repeated_reply()`.
  - `server/mcp_bridge.py`: Cầu nối JSON-RPC 2.0 MCP qua `/ws` giữa ESP32 và Gemini Function Calling.
  - `server/config_store.py` & `server/static/index.html`: Lưu cấu hình và giao diện Web Control Panel.

---

## 4. Firmware, Giao diện Mẫu A, Assets & Build/Flash

### Giao diện Mẫu A & Chấm trạng thái (`240×240`)
- Nền đen `#000000`, ẩn hoàn toàn khung chữ phụ đề (`display_->SetHideSubtitle(true)`).
- Góc trên bên trái: `[Wi-Fi] HH:MM` màu trắng.
- Chấm tròn trạng thái ở góc trên bên phải:
  - `Idle`: Ẩn chấm
  - `Listening`: Xanh lá (`#22C55E`)
  - `Speaking`: Xanh dương (`#3B82F6`)
  - `Starting / Connecting / Activating / Upgrading`: Vàng cam (`#F59E0B`)
  - `WifiConfiguring`: Tím (`#A855F7`)
  - `FatalError`: Đỏ (`#EF4444`)

### Chibi Assets (`25 GIF` + WakeNet `wn9_hiesp`)
- Nguồn GIF gốc: `deskbot cube/charater/assets/`
- Script đóng gói: `scripts/pack_character_gifs.py` → xuất ra `firmware/main/boards/bread-compact-wifi-s3cam/character_gifs/` (tối đa `127` màu + index `127` làm sentinel magenta `(255, 0, 255)` tránh lỗi bóng mờ/ghosting viền đen).
- Đủ **9 cảm xúc** (`neutral`, `thinking`, `happy`, `loving`, `embarrassed`, `sad`, `crying`, `angry`, `sleepy`) kèm pha `*_in.gif`/`*_out.gif`, cộng thêm **`greeting.gif`** (vẫy tay chào khi mở máy & khi chào `hi`/`hello`) và **`speaking.gif`** (chạy khi đang nói câu trung tính theo Phương án A).
- Wake word: `"Hi, ESP"` (`wn9_hiesp`).
- Phân vùng `assets`: `8192 KB` tại `0x800000` (dung lượng đóng gói `marcus_gemini_assets.bin` = `7996.1 KB / 8192 KB`).

### MCP Tools trên ESP32 & Server
- **Trên ESP32**: `self.camera.take_photo`, `self.camera.open_viewfinder`, `self.camera.close_viewfinder`, `self.camera.set_mode`, `self.camera.read_and_translate`, `self.focus.start`, `self.focus.status`, `self.focus.stop`, `self.audio_speaker.set_volume`, `self.screen.set_brightness`, `self.screen.snapshot`, `self.get_device_status`.
- **Trên Server**: `set_robot_emotion(emotion, hold)`.

### Build & Nạp Firmware
- **ESP-IDF**: `D:\esp\esp-idf` (dùng ESP-IDF v6.x, không dùng IDF 5.x).
- **Thư mục build không dấu cách**: `D:\xz_gemini_build` (tránh lỗi CMake với khoảng trắng trong `D:\work\gemini server`).
- **Nếu IP PC đổi** (khác `192.168.1.144`): cập nhật `CONFIG_OTA_URL` trong `firmware/main/boards/bread-compact-wifi-s3cam/config.json` và `firmware/main/Kconfig.projbuild`, đồng bộ sang `D:\xz_gemini_build`, chạy `idf.py build merge-bin`.
- **Nạp nhanh qua `flash_gemini_firmware.bat`** hoặc `esptool` (`--chip esp32s3 --port COM8 --baud 460800`):
  - **Chỉ nạp App (giữ Wi-Fi NVS)**: `write-flash -z 0x20000 binaries\marcus_gemini_app.bin`
  - **App + Assets (giữ Wi-Fi NVS)**: `write-flash -z 0x20000 binaries\marcus_gemini_app.bin 0x800000 binaries\marcus_gemini_assets.bin`
  - **Full Flash (xóa cài lại từ `0x0`)**: `write-flash -z 0x0 binaries\marcus_gemini_full.bin`

---

## 5. Checklist QA & Quy trình kiểm thử

- **File checklist**: `D:\work\gemini server\Marcus_Robot_Checklist_KiemTra_DanhGia.xlsx`
  - Sheet `Tong_Quan_Danh_Gia`: Bảng tổng hợp tự động theo 10 nhóm + bảng tra cứu màu chấm Mẫu A.
  - Sheet `Checklist_Chi_Tiet`: **68 test case** (`TC-01` → `TC-68`).
  - Sheet `Kha_Nang_AI_Tu_Kiem_Tra`: Phân loại 3 mức kiểm tra:
    1. **AI tự test trực tiếp**: UART `COM8` (boot, Assets, OV3660, Wi-Fi, OTA, SRAM), GIF assets, REST `/api/*`, `/vision/explain`, Gemini Live `/ws`, và các MCP tool khi ESP32 đang mở phiên `/ws`.
    2. **AI test bán tự động**: Bạn bấm nút `BOOT` / nói `"Hi, ESP"` / giơ vật trước `OV3660`, AI đọc log `COM8` + server + `self.screen.snapshot`.
    3. **Người dùng đánh giá trực tiếp**: Độ mượt LCD 60Hz, chất lượng loa ngoài trong phòng, độ nhạy mic & cảm giác bấm nút.
