#include <Arduino.h>
#include <WiFi.h>
#include <ESP_I2S.h>
#include <math.h>
#include <string.h>
#include <mp3dec.h>
#include "audio_manager.h"
#include "config.h"

namespace {

enum AudioCmdType : uint8_t {
    AUDIO_CMD_BEEP = 0,
    AUDIO_CMD_MP3_URL,
    AUDIO_CMD_TTS
};

struct AudioRequest {
    AudioCmdType type;
    int freqHz;
    int durationMs;
    char payload[384];
    char lang[8];
};

// Dynamic WiFi sleep guard: nonaktifkan modem sleep saat HTTP fetch,
// lalu aktifkan kembali otomatis di semua jalur return.
struct ScopedWiFiNoSleep {
    ScopedWiFiNoSleep() { WiFi.setSleep(false); }
    ~ScopedWiFiNoSleep() { WiFi.setSleep(true); }
};

I2SClass i2s;
int currentRate = AUDIO_DEFAULT_SAMPLE_RATE;
QueueHandle_t audioQueue = nullptr;
volatile bool busyFlag = false;

// ---------- I2S 32-bit mono writer (identik dengan beep-test-max98357a) ----------
class I2SWriter32 {
public:
    void setRate(int hz) {
        if (hz <= 0 || hz == currentRate) return;
        currentRate = hz;
        i2s.configureTX(hz, I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
        Serial.printf("[AUDIO][I2S] rate -> %d Hz\n", hz);
    }

    // n = jumlah sample mono; konversi int16 -> int32 (<<17 = 2x gain)
    void writeMono(const int16_t* samples, int n) {
        for (int i = 0; i < n; i++) {
            int64_t v = (int64_t)samples[i] * 131072;
            if (v > INT32_MAX) v = INT32_MAX;
            if (v < INT32_MIN) v = INT32_MIN;
            buf32[idx++] = (int32_t)v;
            if (idx >= CHUNK_SAMPLES) {
                i2s.write((uint8_t*)buf32, CHUNK_SAMPLES * sizeof(int32_t)); // 880 byte
                idx = 0;
            }
        }
    }

    // Flush sisa sample + 1 frame hening agar akhir suara bersih tanpa pop
    void flushSilence() {
        if (idx > 0) {
            memset(&buf32[idx], 0, (CHUNK_SAMPLES - idx) * sizeof(int32_t));
            i2s.write((uint8_t*)buf32, CHUNK_SAMPLES * sizeof(int32_t));
            idx = 0;
        }
        memset(buf32, 0, sizeof(buf32));
        i2s.write((uint8_t*)buf32, CHUNK_SAMPLES * sizeof(int32_t));
    }

private:
    static constexpr int CHUNK_SAMPLES = 220;
    int32_t buf32[CHUNK_SAMPLES] = {0};
    int idx = 0;
};

I2SWriter32 writer;

// ---------- URL encoding ----------
String urlEncode(const char* str) {
    String out;
    if (!str) return out;
    out.reserve(strlen(str) * 2);
    for (size_t i = 0; str[i] != '\0'; i++) {
        unsigned char c = (unsigned char)str[i];
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else if (c == ' ') {
            out += "%20";
        } else {
            char b[4];
            snprintf(b, sizeof(b), "%%%02X", c);
            out += b;
        }
    }
    return out;
}

// Parse: "http://host[:port]/path", "host[:port]/path", atau "/path"
bool parseHttpUrl(const char* rawUrl, String& hostOut, uint16_t& portOut, String& pathOut) {
    if (!rawUrl || rawUrl[0] == '\0') return false;

    String u(rawUrl);
    u.trim();
    if (u.isEmpty()) return false;

    portOut = 80;

    if (u.startsWith("/")) {
        hostOut = AUDIO_DEFAULT_MP3_HOST;
        pathOut = u;
        return true;
    }

    if (u.startsWith("http://")) {
        u.remove(0, 7);
    } else if (u.startsWith("https://")) {
        Serial.println("[AUDIO][WARN] Skema https:// tidak didukung bersama MQTTS, fallback ke HTTP port 80");
        u.remove(0, 8);
    }

    int slashIdx = u.indexOf('/');
    String hostPort = (slashIdx >= 0) ? u.substring(0, slashIdx) : u;
    pathOut = (slashIdx >= 0) ? u.substring(slashIdx) : "/";

    int colonIdx = hostPort.indexOf(':');
    if (colonIdx >= 0) {
        hostOut = hostPort.substring(0, colonIdx);
        int parsedPort = hostPort.substring(colonIdx + 1).toInt();
        if (parsedPort > 0 && parsedPort <= 65535) {
            portOut = (uint16_t)parsedPort;
        }
    } else {
        hostOut = hostPort;
    }

    return !hostOut.isEmpty();
}

// ---------- HTTP fetch ke RAM (chunked-aware + timeout + dynamic WiFi sleep) ----------
bool fetchURLToRam(const char* host, uint16_t port, const String& path,
                   uint8_t*& outBuf, size_t& outLen) {
    outBuf = nullptr;
    outLen = 0;

    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[AUDIO][HTTP] Gagal: WiFi belum tersambung");
        return false;
    }

    ScopedWiFiNoSleep wifiGuard;

    WiFiClient client;
    // Arduino-ESP32 v3: Stream::setTimeout() dan setConnectionTimeout() memakai milidetik
    client.setTimeout(AUDIO_HTTP_TIMEOUT_MS);
    client.setConnectionTimeout(AUDIO_HTTP_TIMEOUT_MS);
    if (!client.connect(host, port)) {
        Serial.printf("[AUDIO][HTTP] Gagal konek ke %s:%u\n", host, port);
        return false;
    }

    client.printf("GET %s HTTP/1.1\r\n"
                  "Host: %s\r\n"
                  "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n"
                  "Connection: close\r\n\r\n",
                  path.c_str(), host);

    // Baca status line
    String statusLine = client.readStringUntil('\n');
    statusLine.trim();
    int firstSpace = statusLine.indexOf(' ');
    int statusCode = (firstSpace > 0) ? statusLine.substring(firstSpace + 1).toInt() : 0;
    if (statusCode != 200) {
        Serial.printf("[AUDIO][HTTP] Status gagal (%d): %s\n", statusCode, statusLine.c_str());
        client.stop();
        return false;
    }

    bool chunked = false;
    int contentLength = -1;
    uint32_t headerStart = millis();
    while ((client.connected() || client.available()) &&
           (millis() - headerStart < AUDIO_HTTP_TIMEOUT_MS)) {
        String line = client.readStringUntil('\n');
        if (line == "\r" || line.length() == 0) break;

        String lower = line;
        lower.toLowerCase();
        if (lower.startsWith("transfer-encoding:") && lower.indexOf("chunked") >= 0) {
            chunked = true;
        } else if (lower.startsWith("content-length:")) {
            contentLength = lower.substring(15).toInt();
        }
    }

    if (contentLength > AUDIO_MAX_RAM_BYTES) {
        Serial.printf("[AUDIO][HTTP] File terlalu besar (%d > %d byte)\n",
                      contentLength, AUDIO_MAX_RAM_BYTES);
        client.stop();
        return false;
    }

    size_t cap = (contentLength > 0) ? (size_t)contentLength : 65536;
    if (cap > AUDIO_MAX_RAM_BYTES) cap = AUDIO_MAX_RAM_BYTES;

    uint8_t* buf = (uint8_t*)malloc(cap);
    if (!buf) {
        Serial.printf("[AUDIO][HTTP] Gagal alokasi RAM (%u byte, free=%u)\n",
                      (unsigned)cap, (unsigned)ESP.getFreeHeap());
        client.stop();
        return false;
    }

    size_t used = 0;
    bool truncated = false;
    uint32_t lastActivity = millis();

    if (chunked) {
        while ((client.connected() || client.available()) &&
               (millis() - lastActivity < AUDIO_HTTP_TIMEOUT_MS)) {
            String sizeLine = client.readStringUntil('\n');
            sizeLine.trim();
            if (sizeLine.isEmpty()) continue;
            long sz = strtol(sizeLine.c_str(), nullptr, 16);
            if (sz <= 0) break;

            if (used + (size_t)sz > AUDIO_MAX_RAM_BYTES) {
                Serial.println("[AUDIO][HTTP] Melebihi batas RAM, data dipotong");
                truncated = true;
                break;
            }
            if (used + (size_t)sz > cap) {
                size_t newCap = min((size_t)AUDIO_MAX_RAM_BYTES, used + (size_t)sz + 16384);
                uint8_t* nb = (uint8_t*)realloc(buf, newCap);
                if (!nb) {
                    truncated = true;
                    break;
                }
                buf = nb;
                cap = newCap;
            }

            size_t got = 0;
            while (got < (size_t)sz && (client.connected() || client.available()) &&
                   (millis() - lastActivity < AUDIO_HTTP_TIMEOUT_MS)) {
                int r = client.read(buf + used + got, (size_t)sz - got);
                if (r > 0) {
                    got += (size_t)r;
                    lastActivity = millis();
                } else {
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
            }
            used += got;
            client.readStringUntil('\n'); // trailing CRLF chunk
        }
    } else {
        while ((client.connected() || client.available()) &&
               (millis() - lastActivity < AUDIO_HTTP_TIMEOUT_MS)) {
            if (contentLength > 0 && used >= (size_t)contentLength) break;
            if (used >= AUDIO_MAX_RAM_BYTES) {
                Serial.println("[AUDIO][HTTP] Melebihi batas RAM, data dipotong");
                truncated = true;
                break;
            }
            if (contentLength <= 0 && used + 1024 > cap && cap < AUDIO_MAX_RAM_BYTES) {
                size_t newCap = min((size_t)AUDIO_MAX_RAM_BYTES, cap + 32768);
                uint8_t* nb = (uint8_t*)realloc(buf, newCap);
                if (!nb) {
                    truncated = true;
                    break;
                }
                buf = nb;
                cap = newCap;
            }

            int r = client.read(buf + used, cap - used);
            if (r > 0) {
                used += (size_t)r;
                lastActivity = millis();
            } else {
                vTaskDelay(pdMS_TO_TICKS(1));
            }
        }
    }

    client.stop();
    Serial.printf("[AUDIO][HTTP] Unduh selesai: %u byte%s (free heap=%u)\n",
                  (unsigned)used, truncated ? " [TRUNCATED]" : "", (unsigned)ESP.getFreeHeap());

    if (used < 128) {
        free(buf);
        return false;
    }

    outBuf = buf;
    outLen = used;
    return true;
}

// ---------- Direct Helix MP3 decode ----------
void decodeAndPlayRam(uint8_t* ramBuf, size_t ramLen) {
    if (!ramBuf || ramLen < 4) return;

    HMP3Decoder dec = MP3InitDecoder();
    if (!dec) {
        Serial.println("[AUDIO][DEC] MP3InitDecoder gagal (heap kurang?)");
        return;
    }

    unsigned char* readPtr = ramBuf;
    int bytesLeft = (int)ramLen;
    // Skip header ID3v2 jika ada (mis. tag metadata di awal MP3)
    if (bytesLeft > 10 && memcmp(readPtr, "ID3", 3) == 0) {
        int tagSize = ((readPtr[6] & 0x7F) << 21) |
                      ((readPtr[7] & 0x7F) << 14) |
                      ((readPtr[8] & 0x7F) << 7) |
                      (readPtr[9] & 0x7F);
        int skip = 10 + tagSize;
        if (skip < bytesLeft) {
            readPtr += skip;
            bytesLeft -= skip;
        }
    }

    short pcm[2304];
    int frames = 0;
    uint32_t t0 = millis();

    while (bytesLeft > 4) {
        int r = MP3FindSyncWord(readPtr, bytesLeft);
        if (r < 0) break;
        readPtr += r;
        bytesLeft -= r;

        int err = MP3Decode(dec, &readPtr, &bytesLeft, pcm, 0);
        if (err) {
            readPtr++;
            bytesLeft--;
            continue;
        }

        MP3FrameInfo fi;
        MP3GetLastFrameInfo(dec, &fi);
        if (fi.nChans <= 0 || fi.outputSamps <= 0) continue;

        int framesOut = fi.outputSamps / fi.nChans;
        if (fi.nChans == 2) {
            // Downmix stereo -> mono in-place agar MP3 stereo tetap terdengar benar
            for (int i = 0; i < framesOut; i++) {
                pcm[i] = (int16_t)(((int32_t)pcm[2 * i] + (int32_t)pcm[2 * i + 1]) / 2);
            }
        }

        writer.setRate(fi.samprate);
        writer.writeMono(pcm, framesOut);
        frames++;
    }

    writer.flushSilence();
    MP3FreeDecoder(dec);
    Serial.printf("[AUDIO][DEC] Selesai: frames=%d durasi=%lu ms (free heap=%u)\n",
                  frames, (unsigned long)(millis() - t0), (unsigned)ESP.getFreeHeap());
}

// ---------- Beep (32-bit I2S path) ----------
void beep32(int freq, int ms) {
    freq = constrain(freq, 100, 8000);
    ms = constrain(ms, 20, 5000);

    writer.setRate(AUDIO_DEFAULT_SAMPLE_RATE);
    int n = currentRate * ms / 1000;
    int16_t tone[576];
    int sent = 0;
    while (sent < n) {
        int chunk = min(576, n - sent);
        for (int i = 0; i < chunk; i++) {
            int t = sent + i;
            tone[i] = (int16_t)(12000 * sinf(2.0f * 3.14159265f * freq * t / (float)currentRate));
        }
        writer.writeMono(tone, chunk);
        sent += chunk;
    }
    writer.flushSilence();
    Serial.printf("[AUDIO][BEEP] %d Hz / %d ms selesai\n", freq, ms);
}

// ---------- FreeRTOS worker task ----------
void audioTask(void* param) {
    (void)param;
    AudioRequest req;

    for (;;) {
        if (xQueueReceive(audioQueue, &req, portMAX_DELAY) == pdTRUE) {
            busyFlag = true;

            switch (req.type) {
                case AUDIO_CMD_BEEP:
                    beep32(req.freqHz, req.durationMs);
                    break;

                case AUDIO_CMD_MP3_URL: {
                    String host;
                    uint16_t port = 80;
                    String path;
                    if (parseHttpUrl(req.payload, host, port, path)) {
                        Serial.printf("[AUDIO][MP3] GET http://%s:%u%s\n",
                                      host.c_str(), port, path.c_str());
                        uint8_t* ramBuf = nullptr;
                        size_t ramLen = 0;
                        if (fetchURLToRam(host.c_str(), port, path, ramBuf, ramLen)) {
                            decodeAndPlayRam(ramBuf, ramLen);
                            free(ramBuf);
                        }
                    } else {
                        Serial.printf("[AUDIO][MP3] URL tidak valid: %s\n", req.payload);
                    }
                    break;
                }

                case AUDIO_CMD_TTS: {
                    const char* lang = (req.lang[0] != '\0') ? req.lang : "id";
                    String path = String("/translate_tts?ie=UTF-8&q=") +
                                  urlEncode(req.payload) + "&tl=" + lang + "&client=tw-ob";
                    Serial.printf("[AUDIO][TTS] (%s) \"%s\"\n", lang, req.payload);
                    uint8_t* ramBuf = nullptr;
                    size_t ramLen = 0;
                    if (fetchURLToRam(AUDIO_TTS_HOST, 80, path, ramBuf, ramLen)) {
                        decodeAndPlayRam(ramBuf, ramLen);
                        free(ramBuf);
                    }
                    break;
                }
            }

            busyFlag = false;
        }
    }
}

bool enqueueRequest(const AudioRequest& req) {
    if (!audioQueue) {
        Serial.println("[AUDIO][ERROR] initAudio() belum dipanggil");
        return false;
    }
    if (xQueueSend(audioQueue, &req, 0) != pdTRUE) {
        Serial.println("[AUDIO][WARN] Antrean audio penuh, permintaan diabaikan");
        return false;
    }
    return true;
}

} // namespace

void initAudio() {
    if (audioQueue != nullptr) return;

    // Konfigurasi I2S identik dengan beep-test-max98357a:
    // 32-bit data, MONO, slot LEFT, pins BCLK=4, LRC=5, DIN=6
    i2s.setPins(I2S_BCLK, I2S_LRC, I2S_DIN);
    if (!i2s.begin(I2S_MODE_STD, AUDIO_DEFAULT_SAMPLE_RATE,
                   I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
        Serial.println("[AUDIO][ERROR] i2s.begin() gagal!");
        return;
    }
    i2s.configureTX(AUDIO_DEFAULT_SAMPLE_RATE,
                    I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
    delay(50);

    audioQueue = xQueueCreate(AUDIO_QUEUE_LENGTH, sizeof(AudioRequest));
    if (!audioQueue) {
        Serial.println("[AUDIO][ERROR] Gagal membuat FreeRTOS audioQueue");
        return;
    }

    BaseType_t ok = xTaskCreate(audioTask, "audio", AUDIO_TASK_STACK_SIZE,
                                nullptr, AUDIO_TASK_PRIORITY, nullptr);
    if (ok != pdPASS) {
        Serial.println("[AUDIO][ERROR] Gagal membuat FreeRTOS audioTask");
        return;
    }

    Serial.printf("[OK] AUDIO MAX98357A siap (BCLK=%d, LRC=%d, DIN=%d, free heap=%u)\n",
                  I2S_BCLK, I2S_LRC, I2S_DIN, (unsigned)ESP.getFreeHeap());
}

bool audioPlayBeep(int freqHz, int durationMs) {
    AudioRequest req{};
    req.type = AUDIO_CMD_BEEP;
    req.freqHz = freqHz;
    req.durationMs = durationMs;
    return enqueueRequest(req);
}

bool audioPlayMp3Url(const char* url) {
    if (!url || url[0] == '\0') return false;
    AudioRequest req{};
    req.type = AUDIO_CMD_MP3_URL;
    strlcpy(req.payload, url, sizeof(req.payload));
    return enqueueRequest(req);
}

bool audioSpeak(const char* text, const char* lang) {
    if (!text || text[0] == '\0') return false;
    AudioRequest req{};
    req.type = AUDIO_CMD_TTS;
    strlcpy(req.payload, text, sizeof(req.payload));
    strlcpy(req.lang, (lang && lang[0] != '\0') ? lang : "id", sizeof(req.lang));
    return enqueueRequest(req);
}

bool audioIsBusy() {
    if (!audioQueue) return false;
    return busyFlag || uxQueueMessagesWaiting(audioQueue) > 0;
}
