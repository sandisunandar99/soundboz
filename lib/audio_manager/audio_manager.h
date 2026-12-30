#pragma once

void initAudio();

// Non-blocking: memasukkan permintaan audio ke FreeRTOS queue (diputar berurutan).
bool audioPlayBeep(int freqHz = 1000, int durationMs = 200);
bool audioPlayMp3Url(const char* url);
bool audioSpeak(const char* text, const char* lang = "id");
bool audioIsBusy();
