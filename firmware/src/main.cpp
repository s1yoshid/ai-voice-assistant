#include <Arduino.h>
#include <M5Unified.h>
#include <FastLED.h>
#include <WiFi.h>
#include <WebSocketsClient.h>
#include "freertos/ringbuf.h"
#include "secrets.h"

// Only 1 RGB LED on Atom Echo
#define NUM_LEDS 1
// Atom Echo RGB LED (SK6812) on GPIO 27
#define LED_PIN 27

// Define the array of leds
CRGB leds[NUM_LEDS];

const char *WIFI_SSID = SECRET_SSID;
const char *WIFI_PASSWORD = SECRET_PASS;
const char *WS_SERVER_HOST = SECRET_HOST;
uint16_t WS_SERVER_PORT = SECRET_PORT;
const char *WS_SERVER_URL = SECRET_URL;

WebSocketsClient ws_client;

// ─── Audio constants ───────────────────────────────────────────────────────────
#define SAMPLE_RATE          16000
#define AUDIO_CHUNK_SIZE     2048                               // Bytes per inbound playback chunk

// ─── Recording ──────────────────────────────────────────────────
#define NUM_REC_BUFFS 3
#define REC_BUFF_SIZE 1600                                // Size of record buffer in audio samples
//#define SAMPLE_RECORD_LENGTH 1600                         // Number of samples to copy into record buffer from I2S DMA buffers

static int16_t recordBuffer[NUM_REC_BUFFS][REC_BUFF_SIZE];
int activeBuffer = 0;
int calls = 0;

// ─── Playback: FreeRTOS No-Split ring buffer ───────────────────────────────────
// Holds 4 chunks of AUDIO_CHUNK_SIZE bytes each.
// No-Split guarantees each item is contiguous → can pass pointer directly to playRaw.
#define PLAYBACK_RING_SLOTS 4
// FreeRTOS No-Split ring buffer needs a small overhead per item (8 bytes header).
#define PLAYBACK_RING_SIZE  ((AUDIO_CHUNK_SIZE + 8) * PLAYBACK_RING_SLOTS)

RingbufHandle_t playback_rb = nullptr;
bool            speaker_ready = false; // gate enableSpeaker() to one call per interaction

// ─── Helpers ───────────────────────────────────────────────────────────────────
void enableMic()
{
    M5.Speaker.end();
    speaker_ready = false;

    auto mic_cfg = M5.Mic.config();
    mic_cfg.sample_rate = SAMPLE_RATE;
    mic_cfg.stereo      = false;
    M5.Mic.config(mic_cfg);
    M5.Mic.begin();
}

void enableSpeaker()
{
    if (speaker_ready) return; // already initialised for this interaction
    M5.Mic.end();

    auto spk_cfg = M5.Speaker.config();
    // sample_rate intentionally omitted — let it default to 48000
    // spk_cfg.sample_rate = SAMPLE_RATE;
    spk_cfg.stereo      = false;
    M5.Speaker.config(spk_cfg);
    M5.Speaker.begin();

    speaker_ready = true;
}

// ─── WebSocket callback ────────────────────────────────────────────────────────
// Runs inside client.poll() — must return quickly.
// Only responsibility: push raw bytes into the ring buffer.
void ws_event_callback(WStype_t type, uint8_t * payload, size_t length)
{
    if (type == WStype_BIN)
    {
        const uint8_t *rawData   = payload;
        size_t         totalBytes = length;

        // Serial.printf("[RX] %d bytes from server\n", totalBytes);

        // Enable speaker on first chunk of a new response
        enableSpeaker();

        // Non-blocking send into ring buffer (timeout = 0).
        // If the buffer is full we drop the chunk rather than blocking poll().
        BaseType_t sent = xRingbufferSend(playback_rb, rawData, totalBytes, 0);
        if (sent != pdTRUE)
        {
            Serial.println("[WARN] Playback ring buffer full — chunk dropped!");
        }
    }
    else if (type == WStype_TEXT)
    {
        String msg = String((char *)payload);
        if (msg == "PLAYBACK_DONE")
        {
            Serial.println("[INFO] Server finished streaming.");
            // Don't call Speaker.end() here — let loop() drain the ring buffer first.
            // Speaker.end() is called after the ring buffer empties (see loop()).
        }
        else
        {
            // Serial.printf("[MSG] %s\n", msg.c_str());
        }
    }
}

// ─── Setup ────────────────────────────────────────────────────────────────────
void setup()
{
    auto cfg = M5.config();
    M5.begin(cfg);

    Serial.begin(115200);
    Serial.println("Atom Echo initialised");

    Serial.println("Board ID: " + String(int(M5.getBoard())));

    FastLED.addLeds<SK6812, LED_PIN, GRB>(leds, NUM_LEDS);

    // Create the No-Split ring buffer before connecting
    playback_rb = xRingbufferCreate(PLAYBACK_RING_SIZE, RINGBUF_TYPE_NOSPLIT);
    if (playback_rb == nullptr)
    {
        Serial.println("[ERROR] Failed to create playback ring buffer!");
    }

    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    Serial.print("Connecting to WiFi");
    while (WiFi.status() != WL_CONNECTED)
    {
        delay(500);
        Serial.print(".");
    }
    WiFi.setSleep(false); // so connection doesn't sleep leading to long sends after long idle session

    Serial.printf("\nConnected: %s\n", WiFi.localIP().toString().c_str());

    ws_client.onEvent(ws_event_callback);

    Serial.println("Connecting to WebSocket server...");

    ws_client.begin(WS_SERVER_HOST, WS_SERVER_PORT, WS_SERVER_URL);

    // try every 5000 ms again if connection has failed
    // idk if this happens every time connection disconnects or just initially
    ws_client.setReconnectInterval(5000);

    leds[0] = CRGB::Red;
    FastLED.show();
    Serial.println("Hold button to record.");
}

// ─── Loop ─────────────────────────────────────────────────────────────────────
void loop()
{
    ws_client.loop();
    M5.update();

    // ── Playback: feed ring buffer → speaker ──────────────────────────────────
    // Only attempt if speaker is initialised and not currently playing a chunk.
    if (speaker_ready && !M5.Speaker.isPlaying())
    {
        size_t   itemSize = 0;
        void    *item     = xRingbufferReceive(playback_rb, &itemSize, 0); // non-blocking

        if (item != nullptr)
        {
            M5.Speaker.playRaw((const int16_t *)item, itemSize / sizeof(int16_t),
                               SAMPLE_RATE, false, 1, 0);

            // Return item to ring buffer *after* handing pointer to DMA.
            // playRaw with stop_current_audio=false queues internally, so the
            // DMA will keep reading this memory until the chunk finishes.
            // We must NOT return the item until playback of this chunk is done.
            // So we wait here (briefly, in loop — not in callback).
            while (M5.Speaker.isPlaying())
                vTaskDelay(pdMS_TO_TICKS(1));

            vRingbufferReturnItem(playback_rb, item);
        }
        else
        {
            // Ring buffer empty and speaker idle — all chunks drained
            if (speaker_ready)
            {
                // Check if server signalled done (no more chunks expected)
                // speaker_ready stays true until next mic session,
                // so we only end the speaker when the buffer has been fully drained.
                // (PLAYBACK_DONE handler already printed the log; nothing else needed here.)
            }
        }
    }

    // ── Recording: button held ────────────────────────────────────────────────
    if (M5.BtnA.wasPressed())
    {
        leds[0] = CRGB::Green;
        FastLED.show();
        Serial.println("[REC] Started.");
        enableMic();
    }

    if (M5.BtnA.isPressed())
    {
        if (calls >= 1 && M5.Mic.isRecording() == 0) {
            Serial.println("[MIC] queue empty: samples lost");
            Serial.printf("[MIC] millisecond time: %d\n", millis());
            Serial.printf("[MIC] call number: %d \n", calls);
        }
        if (M5.Mic.record(&recordBuffer[activeBuffer][0], REC_BUFF_SIZE)) {
            activeBuffer = (activeBuffer + 1) % 3;

            if (++calls >= 3) {
                // around the send
                uint32_t t0 = millis();
                ws_client.sendBIN((uint8_t *)recordBuffer[activeBuffer], REC_BUFF_SIZE * sizeof(int16_t));
                uint32_t dt = millis() - t0;
                if (dt > 50) Serial.printf("[WS] slow send: %u ms\n", dt);
            }
        }
    }

    if (M5.BtnA.wasReleased())
    {
        Serial.println("[REC] Stopped.");
        leds[0] = CRGB::Red;
        FastLED.show();

        while (M5.Mic.isRecording()) vTaskDelay(1);  // let queued records finish

        // Requests registered but not yet sent: the last min(calls, 2), oldest first
        int unsent = (calls < 2) ? calls : 2;
        for (int i = 0; i < unsent; i++)
        {
            int idx = (activeBuffer - unsent + i + 3) % 3;
            ws_client.sendBIN((uint8_t *)recordBuffer[idx],
                            REC_BUFF_SIZE * sizeof(int16_t));
        }
        calls = 0;
        activeBuffer = 0;
        ws_client.sendTXT("STOP_STREAM");
    }
}
