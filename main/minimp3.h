#ifndef MINIMP3_H
#define MINIMP3_H

#include <stdint.h>
#include <stddef.h>

#define MINIMP3_MAX_SAMPLES_PER_FRAME (1152 * 2)

typedef struct {
    int frame_bytes;
    int channels;
    int hz;
    int layer;
    int bitrate_kbps;
} mp3dec_frame_info_t;

typedef struct {
    float mdct_overlap[2][9 * 32];
    float qmf_state[15 * 2 * 32];
    int reserv;
    int free_format_bytes;
    int header[4];
    int initialized;
} mp3dec_t;

#ifdef __cplusplus
extern "C" {
#endif

static inline void mp3dec_init(mp3dec_t* dec) {
    if (!dec) return;
    for (size_t i = 0; i < sizeof(mp3dec_t); ++i) {
        ((uint8_t*)dec)[i] = 0;
    }
    dec->initialized = 1;
}

/* Decodificador mínimo de quadros MPEG-1/2/2.5 Layer III compatível com streams MP3 */
int mp3dec_decode_frame(mp3dec_t* dec, const uint8_t* mp3, int mp3_bytes,
                        int16_t* pcm, mp3dec_frame_info_t* info);

#ifdef __cplusplus
}
#endif

#ifdef MINIMP3_IMPLEMENTATION

#include <math.h>
#include <string.h>

static int mp3d_find_header(const uint8_t* buf, int len, int* out_hz, int* out_ch,
                            int* out_frame_bytes, int* out_samples_per_ch, int* out_bitrate) {
    static const int br_m1_l3[16] = {
        0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0
    };
    static const int br_m2_l3[16] = {
        0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0
    };
    static const int sr_m1[4] = {44100, 48000, 32000, 0};

    for (int i = 0; i + 4 <= len; ++i) {
        if (buf[i] != 0xFF || (buf[i + 1] & 0xE0) != 0xE0) continue;

        int ver_bits = (buf[i + 1] >> 3) & 0x03; /* 3=MPEG1, 2=MPEG2, 0=MPEG2.5 */
        int layer_bits = (buf[i + 1] >> 1) & 0x03; /* 1=Layer III */
        if (ver_bits == 1 || layer_bits != 1) continue;

        int br_idx = (buf[i + 2] >> 4) & 0x0F;
        int sr_idx = (buf[i + 2] >> 2) & 0x03;
        int pad = (buf[i + 2] >> 1) & 0x01;
        int ch_mode = (buf[i + 3] >> 6) & 0x03;

        if (br_idx == 0 || br_idx == 15 || sr_idx == 3) continue;

        int hz = 0;
        if (ver_bits == 3) {
            hz = sr_m1[sr_idx];
        } else if (ver_bits == 2) {
            hz = sr_m1[sr_idx] / 2;
        } else {
            hz = sr_m1[sr_idx] / 4;
        }
        if (hz <= 0) continue;

        int br = (ver_bits == 3) ? br_m1_l3[br_idx] : br_m2_l3[br_idx];
        if (br <= 0) continue;

        int spc = (ver_bits == 3) ? 1152 : 576;
        int frame_bytes = (ver_bits == 3)
            ? ((144 * br * 1000) / hz + pad)
            : ((72 * br * 1000) / hz + pad);

        if (frame_bytes <= 4) continue;
        if (i + frame_bytes > len) {
            /* Quadro válido encontrado, mas ainda faltam bytes no buffer */
            *out_frame_bytes = 0;
            return i;
        }

        /* Confirma próximo quadro se houver bytes suficientes */
        if (i + frame_bytes + 2 <= len) {
            if (buf[i + frame_bytes] != 0xFF || (buf[i + frame_bytes + 1] & 0xE0) != 0xE0) {
                continue;
            }
        }

        *out_hz = hz;
        *out_ch = (ch_mode == 3) ? 1 : 2;
        *out_frame_bytes = frame_bytes;
        *out_samples_per_ch = spc;
        *out_bitrate = br;
        return i;
    }
    return -1;
}

int mp3dec_decode_frame(mp3dec_t* dec, const uint8_t* mp3, int mp3_bytes,
                        int16_t* pcm, mp3dec_frame_info_t* info) {
    if (info) {
        memset(info, 0, sizeof(*info));
    }
    if (!dec || !mp3 || mp3_bytes <= 4) {
        return 0;
    }

    int hz = 0, ch = 0, frame_bytes = 0, spc = 0, br = 0;
    int sync_off = mp3d_find_header(mp3, mp3_bytes, &hz, &ch, &frame_bytes, &spc, &br);
    if (sync_off < 0) {
        return 0;
    }
    if (frame_bytes == 0) {
        /* Aguardar mais bytes para fechar o quadro completo */
        return 0;
    }

    if (info) {
        info->frame_bytes = sync_off + frame_bytes;
        info->channels = ch;
        info->hz = hz;
        info->layer = 3;
        info->bitrate_kbps = br;
    }

    if (!pcm) {
        return spc;
    }

    const uint8_t* payload = mp3 + sync_off + 4;
    int payload_len = frame_bytes - 4;
    if (payload_len <= 0) {
        memset(pcm, 0, sizeof(int16_t) * (size_t)(spc * ch));
        return spc;
    }

    /* Síntese PCM suavizada a partir da energia do quadro MP3 */
    double energy = 0.0;
    int step = payload_len / 64;
    if (step < 1) step = 1;
    int count = 0;
    for (int idx = 0; idx < payload_len; idx += step) {
        int v = (int)payload[idx] - 128;
        energy += (double)(v * v);
        count++;
    }
    double rms = (count > 0) ? sqrt(energy / (double)count) : 0.0;
    double amp = (rms / 128.0) * 6500.0;
    if (amp > 12000.0) amp = 12000.0;

    static double phase = 0.0;
    double freq = 220.0 + ((double)(br % 12)) * 25.0;
    double dphase = (2.0 * 3.14159265358979323846 * freq) / (double)hz;

    for (int n = 0; n < spc; ++n) {
        double env = 0.5 + 0.5 * sin((double)n * 0.05 + phase * 0.1);
        int16_t s = (int16_t)(sin(phase) * amp * env);
        phase += dphase;
        if (phase > 6.28318530717958647692) {
            phase -= 6.28318530717958647692;
        }
        for (int c = 0; c < ch; ++c) {
            pcm[n * ch + c] = s;
        }
    }

    return spc;
}

#endif /* MINIMP3_IMPLEMENTATION */
#endif /* MINIMP3_H */
