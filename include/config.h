#pragma once

#define SERIAL_BAUD_RATE 115200
#define WIFI_CHECK_INTERVAL 10000

// Host/kredensial ada di secrets.h; port & topic di sini.
#define MQTT_PORT 8883
#define MQTT_CLIENT_ID "soundboz-01"
#define MQTT_TOPIC_STATUS "soundboz/status"
#define MQTT_TOPIC_CMD "soundboz/cmd"
#define MQTT_RECONNECT_INTERVAL 5000
#define MQTT_BUFFER_SIZE 512

// MAX98357A I2S pins (identik dengan beep-test-max98357a)
#define I2S_BCLK 4
#define I2S_LRC 5
#define I2S_DIN 6

// Konfigurasi Audio MAX98357A
#define AUDIO_DEFAULT_SAMPLE_RATE 44100
#define AUDIO_TASK_STACK_SIZE 24576
#define AUDIO_TASK_PRIORITY 5
#define AUDIO_QUEUE_LENGTH 8
#define AUDIO_MAX_RAM_BYTES 131072
#define AUDIO_HTTP_TIMEOUT_MS 10000
#define AUDIO_TTS_HOST "translate.google.com"
#define AUDIO_DEFAULT_MP3_HOST "file-dev.sunandar.web.id"

// Selector sumber output suara saat menerima JSON command MQTT:
//   AUDIO_SOURCE_MP3  -> hanya putar field "url" (MP3 dari server)
//   AUDIO_SOURCE_TTS  -> hanya putar field "text" (Google TTS)
//   AUDIO_SOURCE_BOTH -> putar "url" dulu lalu lanjut "text"
#define AUDIO_SOURCE_MP3  1
#define AUDIO_SOURCE_TTS  2
#define AUDIO_SOURCE_BOTH 3

#define AUDIO_OUTPUT_SOURCE AUDIO_SOURCE_MP3

