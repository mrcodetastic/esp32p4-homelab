#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char container[12];    // "mp4", "mkv", "webm", "mpegts", "avi"
    char video_codec[16];  // "h264", "hevc", "vp9", "av1"
    char audio_codec[16];  // "aac", "ac3", "eac3", "opus", "mp3", "dts"
    uint16_t width;
    uint16_t height;
    uint64_t runtime_ticks; // 100ns units (1s = 10,000,000)
    uint32_t bitrate;       // bits/sec
} jf_media_probe_t;

/**
 * @brief Lightweight MP4/MKV header probe (reads only metadata boxes/headers, never full file).
 */
void jf_probe_file(const char *ff_path, uint64_t file_size, jf_media_probe_t *out);

#ifdef __cplusplus
}
#endif
