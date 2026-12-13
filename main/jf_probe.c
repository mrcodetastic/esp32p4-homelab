#include "jf_probe.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "ff.h"

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | rd_be32(p + 4);
}

static uint16_t rd_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void set_ext_defaults(const char *path, jf_media_probe_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->container, "mp4", sizeof(out->container));
    strlcpy(out->video_codec, "h264", sizeof(out->video_codec));
    strlcpy(out->audio_codec, "aac", sizeof(out->audio_codec));
    out->width = 1920;
    out->height = 1080;

    const char *dot = strrchr(path, '.');
    if (!dot) return;
    if (strcasecmp(dot, ".mkv") == 0) {
        strlcpy(out->container, "mkv", sizeof(out->container));
    } else if (strcasecmp(dot, ".webm") == 0) {
        strlcpy(out->container, "webm", sizeof(out->container));
        strlcpy(out->video_codec, "vp9", sizeof(out->video_codec));
        strlcpy(out->audio_codec, "opus", sizeof(out->audio_codec));
    } else if (strcasecmp(dot, ".ts") == 0) {
        strlcpy(out->container, "mpegts", sizeof(out->container));
    } else if (strcasecmp(dot, ".avi") == 0) {
        strlcpy(out->container, "avi", sizeof(out->container));
    } else if (strcasecmp(dot, ".mov") == 0) {
        strlcpy(out->container, "mov", sizeof(out->container));
    }
}

/* ---------- Lightweight MP4/MOV moov parser ---------- */
static void parse_mp4_moov(const uint8_t *buf, size_t len, int depth, jf_media_probe_t *out)
{
    if (depth > 8) return;
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint64_t sz = rd_be32(buf + pos);
        const char *tag = (const char *)(buf + pos + 4);
        size_t hdr = 8;
        if (sz == 1 && pos + 16 <= len) {
            sz = rd_be64(buf + pos + 8);
            hdr = 16;
        } else if (sz == 0) {
            sz = len - pos;
        }
        if (sz < hdr || pos + sz > len) break;

        const uint8_t *body = buf + pos + hdr;
        size_t blen = (size_t)(sz - hdr);

        if (memcmp(tag, "mvhd", 4) == 0 && blen >= 20) {
            uint8_t ver = body[0];
            if (ver == 0 && blen >= 20) {
                uint32_t ts = rd_be32(body + 12);
                uint32_t dur = rd_be32(body + 16);
                if (ts > 0 && dur > 0) {
                    out->runtime_ticks = ((uint64_t)dur * 10000000ULL) / ts;
                }
            } else if (ver == 1 && blen >= 32) {
                uint32_t ts = rd_be32(body + 20);
                uint64_t dur = rd_be64(body + 24);
                if (ts > 0 && dur > 0) {
                    out->runtime_ticks = (dur * 10000000ULL) / ts;
                }
            }
        } else if (memcmp(tag, "tkhd", 4) == 0 && blen >= 84) {
            uint8_t ver = body[0];
            size_t w_off = (ver == 1) ? 88 : 76;
            if (blen >= w_off + 8) {
                uint16_t w = rd_be16(body + w_off);
                uint16_t h = rd_be16(body + w_off + 4);
                if (w > 0 && h > 0) {
                    out->width = w;
                    out->height = h;
                }
            }
        } else if (memcmp(tag, "stsd", 4) == 0 && blen >= 16) {
            uint32_t entry_sz = rd_be32(body + 8);
            if (entry_sz >= 8 && 16 <= blen) {
                const char *fcc = (const char *)(body + 12);
                if (memcmp(fcc, "avc1", 4) == 0 || memcmp(fcc, "avc3", 4) == 0) {
                    strlcpy(out->video_codec, "h264", sizeof(out->video_codec));
                } else if (memcmp(fcc, "hvc1", 4) == 0 || memcmp(fcc, "hev1", 4) == 0) {
                    strlcpy(out->video_codec, "hevc", sizeof(out->video_codec));
                } else if (memcmp(fcc, "vp09", 4) == 0) {
                    strlcpy(out->video_codec, "vp9", sizeof(out->video_codec));
                } else if (memcmp(fcc, "av01", 4) == 0) {
                    strlcpy(out->video_codec, "av1", sizeof(out->video_codec));
                } else if (memcmp(fcc, "mp4a", 4) == 0) {
                    strlcpy(out->audio_codec, "aac", sizeof(out->audio_codec));
                } else if (memcmp(fcc, "ac-3", 4) == 0) {
                    strlcpy(out->audio_codec, "ac3", sizeof(out->audio_codec));
                } else if (memcmp(fcc, "ec-3", 4) == 0) {
                    strlcpy(out->audio_codec, "eac3", sizeof(out->audio_codec));
                } else if (memcmp(fcc, "Opus", 4) == 0) {
                    strlcpy(out->audio_codec, "opus", sizeof(out->audio_codec));
                }
            }
        } else if (memcmp(tag, "trak", 4) == 0 || memcmp(tag, "mdia", 4) == 0 ||
                   memcmp(tag, "minf", 4) == 0 || memcmp(tag, "stbl", 4) == 0) {
            parse_mp4_moov(body, blen, depth + 1, out);
        }

        pos += (size_t)sz;
    }
}

static void probe_mp4(FIL *fp, uint64_t file_size, jf_media_probe_t *out)
{
    uint64_t offset = 0;
    uint8_t hdr[16];
    int boxes = 0;

    while (offset + 8 <= file_size && boxes < 64) {
        boxes++;
        if (f_lseek(fp, (FSIZE_t)offset) != FR_OK) break;
        UINT br = 0;
        if (f_read(fp, hdr, 16, &br) != FR_OK || br < 8) break;

        uint64_t sz = rd_be32(hdr);
        if (sz == 1 && br >= 16) {
            sz = rd_be64(hdr + 8);
        } else if (sz == 0) {
            sz = file_size - offset;
        }
        if (sz < 8) break;

        if (memcmp(hdr + 4, "moov", 4) == 0) {
            if (sz <= 512 * 1024) {
                uint8_t *moov = malloc((size_t)sz);
                if (moov) {
                    if (f_lseek(fp, (FSIZE_t)(offset + 8)) == FR_OK &&
                        f_read(fp, moov, (UINT)(sz - 8), &br) == FR_OK) {
                        parse_mp4_moov(moov, br, 0, out);
                    }
                    free(moov);
                }
            }
            break;
        }
        offset += sz;
    }
}

/* ---------- Lightweight MKV/WebM EBML scanner ---------- */
static void probe_mkv(FIL *fp, jf_media_probe_t *out)
{
    const size_t scan_sz = 32768;
    uint8_t *buf = malloc(scan_sz);
    if (!buf) return;

    UINT br = 0;
    if (f_lseek(fp, 0) != FR_OK || f_read(fp, buf, scan_sz, &br) != FR_OK || br < 32) {
        free(buf);
        return;
    }

    // Scan for common CodecID strings in Tracks
    static const struct { const char *id; const char *codec; bool is_vid; } codecs[] = {
        {"V_MPEG4/ISO/AVC",  "h264", true},
        {"V_MPEGH/ISO/HEVC", "hevc", true},
        {"V_VP9",            "vp9",  true},
        {"V_AV1",            "av1",  true},
        {"A_AAC",            "aac",  false},
        {"A_AC3",            "ac3",  false},
        {"A_EAC3",           "eac3", false},
        {"A_DTS",            "dts",  false},
        {"A_OPUS",           "opus", false},
        {"A_MPEG/L3",        "mp3",  false},
    };

    for (size_t c = 0; c < sizeof(codecs) / sizeof(codecs[0]); c++) {
        size_t clen = strlen(codecs[c].id);
        for (size_t i = 0; i + clen <= br; i++) {
            if (memcmp(buf + i, codecs[c].id, clen) == 0) {
                if (codecs[c].is_vid) strlcpy(out->video_codec, codecs[c].codec, sizeof(out->video_codec));
                else strlcpy(out->audio_codec, codecs[c].codec, sizeof(out->audio_codec));
                break;
            }
        }
    }

    free(buf);
}

void jf_probe_file(const char *ff_path, uint64_t file_size, jf_media_probe_t *out)
{
    if (!ff_path || !out) return;
    set_ext_defaults(ff_path, out);

    FIL *fp = malloc(sizeof(FIL));
    if (!fp) return;
    if (f_open(fp, ff_path, FA_READ) == FR_OK) {
        if (strcasecmp(out->container, "mp4") == 0 || strcasecmp(out->container, "mov") == 0) {
            probe_mp4(fp, file_size, out);
        } else if (strcasecmp(out->container, "mkv") == 0 || strcasecmp(out->container, "webm") == 0) {
            probe_mkv(fp, out);
        }
        f_close(fp);
    }
    free(fp);

    if (out->runtime_ticks > 0 && file_size > 0) {
        uint64_t sec = out->runtime_ticks / 10000000ULL;
        if (sec > 0) {
            uint64_t bps = (file_size * 8ULL) / sec;
            out->bitrate = (bps > UINT32_MAX) ? UINT32_MAX : (uint32_t)bps;
        }
    }
}
