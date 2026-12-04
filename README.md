# AI Voice Assistant (Audio Streaming Layer)

Author: Shuusei Yoshida

An ESP32-based voice device that records audio from its microphone, streams it over a WebSocket to a FastAPI server running in Docker, and plays the audio the server sends back through its speaker. Built on the M5Stack Atom Echo.

**Current status:** I am splitting the firmware into FreeRTOS tasks. The repo currently holds two firmware builds:

| PlatformIO environment | Source file | State |
|---|---|---|
| `m5stack-atom-echo` | `src/main.cpp` | Original single-loop design. Records, sends and plays back from `loop()`. |
| `multitask-testing` | `src/multitask_test.cpp` | In progress. WebSocket work runs in its own task. Recording works; playback is not re-added yet. |

On the server, the speech-to-text call, the LLM call and the audio playback loop are commented out in `server/app/main.py` so that recording tests finish faster. The `/ws` endpoint currently collects the audio until `STOP_STREAM`, saves it as `voice_audio.wav`, and replies with text messages only.

## How it works

```
Atom Echo (multitask-testing build)                           Server (Docker, Python)

  loop()                                  networkTask
  SPM1423 mic -> 3 record buffers -> ring buffer -> sendBIN  ---->  WebSocket /ws (port 8080)
  button handling                         ws_client.loop()   <----  text status messages
```

**Push to record.** Hold the button to record and release it to stop. The device then sends a `STOP_STREAM` text message to end the recording.

## FreeRTOS task design

### Why the split

In the single-loop design, `sendBIN` runs in the same loop that feeds the microphone. I saw individual sends take up to about 983 ms, which left the mic queue empty and dropped audio in the middle of an utterance. `WiFi.setSleep(false)` brought the slowest send I measured down to about 55 ms, but recording still should not depend on how long the network takes.

### Tasks

| Task | Priority | Stack | Responsibility |
|---|---|---|---|
| `loop()` (Arduino loop task) | 1 (Arduino default) | Arduino default | Button handling and mic capture; pushes filled buffers into the ring buffer |
| `networkTask` | 2 | 6 KB | Connects Wi-Fi and the WebSocket, makes all WebSocket calls, drains the ring buffer |

### Handoff between tasks

- **Ring buffer:** a 32,768-byte FreeRTOS no-split ring buffer. Each item is one 3,200-byte record buffer (100 ms of audio), so it holds about 10 items, or roughly 1 second.
- **Non-blocking producer:** `loop()` sends with a timeout of 0. If the ring buffer is full, the chunk is dropped and a message is logged, so recording never waits on the network.
- **Record buffers:** three buffers of 1,600 samples rotate through `M5.Mic.record()`. A buffer is copied into the ring buffer two `record()` calls after it was queued.
- **End of recording:** on button release, `loop()` waits for the mic to finish, pushes the last queued buffers, then sets the `stop_requested` flag. `networkTask` sends `STOP_STREAM` once it finds the ring buffer empty.

### Test hooks in the current build

- `networkTask` delays 800 ms before the 50th send after boot, to simulate a network stall. In my tests, recordings of about 20 to 26 seconds arrived complete and sounded clean, including a run with this stall.
- `[MIC] queue empty: samples lost` is logged if the mic queue runs dry. One warning at call 1, at the start of a recording, is expected for now.
- `[WS] slow send` is logged for any send over 50 ms.
- Inbound binary frames are only hex-dumped to serial.

### Audio parameters

| Item | Value |
|---|---|
| Sample rate | 16,000 Hz |
| Channels | Mono |
| Sample format | 16-bit signed PCM (`int16_t`) |
| Capture buffering | 3 buffers of 1,600 samples (3,200 bytes), one WebSocket send per buffer |
| Capture ring buffer (`multitask-testing`) | FreeRTOS no-split, 32,768 bytes |
| Playback chunk (`main.cpp`) | 2,048 bytes per inbound chunk |
| Playback buffering (`main.cpp`) | FreeRTOS no-split ring buffer, 4 slots |

## Repository layout

```
firmware/        ESP32 firmware (PlatformIO project)
  src/main.cpp            single-loop build
  src/multitask_test.cpp  FreeRTOS task split (in progress)
server/          FastAPI WebSocket server and Dockerfile
*.code-workspace VS Code workspace file
```

## Hardware

- M5Stack Atom Echo (ESP32-PICO-D4, SPM1423 PDM microphone, built-in speaker)
- USB cable for flashing
- A computer on the same Wi-Fi network to run the server

## Running it

### 1. Server (requires Docker)

```bash
cd server
cp .env.example .env    # then set LLM_BASE_URL, LLM_MODEL and STT_BASE_URL
docker build -t server:latest .
docker run -d -p 8080:8080 --env-file .env --name my-running-server server:latest
```

All three settings must be present or the server will not start, even while the LLM and speech-to-text calls are commented out.

The device connects to `ws://<server-ip>:8080/ws`. Use the LAN IP of the machine running Docker, and allow port 8080 through that machine's firewall.

### 2. Firmware (VS Code + PlatformIO)

1. Open the workspace file in VS Code with the PlatformIO extension installed.
2. Copy `firmware/secrets.h.example` to `firmware/src/secrets.h` and fill in your values. The port is a number, without quotes:
   ```c
   #define SECRET_SSID "your-wifi-name"
   #define SECRET_PASS "your-wifi-password"
   #define SECRET_HOST "192.168.x.x"
   #define SECRET_PORT 8080
   #define SECRET_URL  "/ws"
   ```
3. Pick an environment and upload to the Atom Echo, from PlatformIO or the command line:
   ```bash
   cd firmware
   pio run -e multitask-testing -t upload    # or -e m5stack-atom-echo
   pio device monitor
   ```

### Library pinning (important)

`platformio.ini` pins `M5Unified@0.2.15` and `M5GFX@0.2.27`. With M5Unified alone, PlatformIO pulls in M5GFX 0.3.0, which detected the Atom Echo as an Atom Lite on my unit and left the microphone unable to record. Pinning M5GFX below 0.3.0 fixes it. Check this before updating dependencies.

## Known limitations

- The `multitask-testing` build has no playback.
- Playback in `main.cpp` is slightly stuttery. I have not yet determined whether the cause is the speaker hardware or my playback buffering design (chunk size, ring buffer depth, or I2S timing).
- No working speech pipeline yet. Speech-to-text and LLM calls are in the server code but currently commented out, and there is no voice synthesis.
- Tested on one Atom Echo and one Windows development machine.

## Roadmap

- Move mic capture into its own record task, completing a three-way split: record task, network task, and playback in `loop()`.
- Re-add playback to the multitask build.
- Fix playback stutter (tune ring buffer slots and chunk sizes, then isolate speaker versus firmware).
- Re-enable and test server-side speech-to-text (whisper.cpp) and the local LLM (llama.cpp).
- Text-to-speech (Kokoro-82M) streamed back to the device.
- Measure end-to-end latency once the pipeline exists.

## Tech

C++ (Arduino framework on PlatformIO), FreeRTOS, M5Unified / M5GFX, links2004/WebSockets, FastLED, I2S, Python, FastAPI, WebSockets, OpenAI Python library, Docker.
