# Marcus-Robot — Gemini Live Server & ESP32-S3-CAM

Phiên bản này thay hoàn toàn server **Xiaozhi** bằng **Gemini Multimodal Live Server** tự host trên PC, giao tiếp âm thanh **Raw PCM16 20ms không qua nén Opus** (16kHz thu từ INMP441 → Gemini Live, 24kHz phát ra loa MAX98357A) để đạt độ trễ thấp nhất, hỗ trợ cắt lời tự nhiên (*barge-in*) và điều khiển trực tiếp Camera OV3660, màn hình ST7789 240×240, Pomodoro Focus.

---

## Cấu trúc thư mục `D:\work\gemini server\`

- `server/` — Gemini Live Server + Giao diện Web điều khiển (`http://localhost:8000`)
  - `app.py` — FastAPI server (`/ota/`, `/ws`, `/vision/explain`, `/api/*`) + Bộ điều tiết PCM 20ms
  - `gemini_live.py` — Kết nối WebSocket trực tiếp tới Gemini Live (`BidiGenerateContent`) + Vision REST
  - `mcp_bridge.py` — Cầu nối MCP của ESP32 ↔ Gemini Function Calling (`take_photo`, `open_viewfinder`, `read_and_translate`, `focus.*`, ...)
  - `config_store.py` — Lưu API Key, Voice, Model, VAD, System Prompt (`server/config.json`)
  - `static/index.html` — Web Control Panel (nhập API key, kiểm tra model, xem phụ đề & ảnh camera)
  - `start_server.bat` — File chạy nhanh Server
- `firmware/` — Toàn bộ mã nguồn ESP32-S3-CAM đã nâng cấp cho Gemini Live
- `binaries/` — Firmware đã biên dịch sẵn:
  - `marcus_gemini_app.bin` — Nạp nhanh vào `0x20000` (**giữ nguyên Wi-Fi đã lưu**)
  - `marcus_gemini_full.bin` — Bản gộp đầy đủ nạp vào `0x0`
- `flash_gemini_firmware.bat` — Script 1 click để nạp firmware khi cắm cổng COM

---

## Bước 1: Chạy Gemini Live Server trên PC

1. Vào [Google AI Studio](https://aistudio.google.com/apikey) lấy **Gemini API Key** (`AIza...`).
2. Mở file [start_server.bat](file:///D:/work/gemini%20server/server/start_server.bat).
3. Mở trình duyệt vào `http://127.0.0.1:8000`:
   - Dán **Gemini API Key** → bấm **Kiểm tra API Key & Model** → bấm **Lưu cấu hình**.
   - Khuyên dùng model `gemini-2.5-flash-native-audio-preview-12-2025` (hoặc `gemini-2.5-flash-native-audio-latest`), giọng `Aoede` hoặc `Puck`, chế độ Vision `live_direct`.

> [!IMPORTANT]
> **Tường lửa Windows (Windows Firewall):**
> Lần đầu chạy, Windows có thể hỏi quyền mạng cho Python/Uvicorn — hãy tích chọn **Private networks** và bấm **Allow access** để ESP32 trong cùng Wi-Fi kết nối được tới cổng `8000` (`http://192.168.1.144:8000`).

---

## Bước 2: Nạp firmware xuống ESP32-S3-CAM

1. Cắm cáp USB-C truyền dữ liệu vào cổng **`UART / COM`** trên ESP32-S3-CAM.
2. Chạy [flash_gemini_firmware.bat](file:///D:/work/gemini%20server/flash_gemini_firmware.bat), nhập cổng COM (ví dụ `COM8`), chọn `[1]` để nạp `marcus_gemini_app.bin` (giữ nguyên Wi-Fi `Ngoc Hien` đã lưu).

---

## Bước 3: Sử dụng & Điều khiển

- **Nói chuyện rảnh tay**: Gọi `"Hi ESP"` hoặc bấm **BOOT x1** → nói tự nhiên bằng tiếng Việt, Gemini phản hồi trực tiếp qua loa và hiện phụ đề lên màn hình 240×240. Có thể nói xen vào bất cứ lúc nào để ngắt câu (*barge-in*), hoặc bấm **BOOT x1** khi robot đang nói để dừng nói ngay.
- **Kính ngắm trực tiếp (Live Viewfinder)**:
  - Bấm đúp **BOOT x2** → mở camera trực tiếp lên màn hình 240×240.
  - Giữ nút **BOOT** → đổi chế độ (`CAM TRỰC TIẾP` → `HỌC TỪ VỰNG EN` → `MẮT ĐỌC NHANH` → `QUÉT ĐỒ VẬT`).
  - Bấm **BOOT x1** khi đang xem cam → chụp ảnh và gửi thẳng vào Gemini Live để phân tích/dịch/học từ vựng ngay.
- **Hỏi camera bằng giọng nói**: Chỉ cần hỏi *"Nhìn xem trên bàn có gì?"*, *"Dịch trang sách này giúp mình"*, *"Bật chế độ tập trung 25 phút"* — Gemini tự gọi công cụ MCP tương ứng trên ESP32.

---

## Nếu IP máy tính thay đổi (không còn là `192.168.1.144`)

1. Kiểm tra IP LAN mới bằng `ipconfig`.
2. Sửa `CONFIG_OTA_URL` trong [config.json](file:///D:/work/gemini%20server/firmware/main/boards/bread-compact-wifi-s3cam/config.json) và [Kconfig.projbuild](file:///D:/work/gemini%20server/firmware/main/Kconfig.projbuild), đồng bộ vào `D:\xz_gemini_build` và build lại với `idf.py build merge-bin`.
3. Nạp lại `marcus_gemini_app.bin` vào `0x20000`.
