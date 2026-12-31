/* OpenAL 1.1 -> miniaudio bridge for Westward Kingdoms (Torque Game Engine).
 *
 * Verified ABI: OpenAL32.dll exports are undecorated __cdecl (caller cleans stack).
 * Covers all 63 dynamic al* / alc* symbols resolved by Westward_Kingdoms.exe:
 *   - 1024 PCM buffers (MONO8/16, STEREO8/16 -> internal s16)
 *   - 128 simultaneous sources with isolated streaming buffer queues (alSourceQueueBuffers /
 *     alSourceUnqueueBuffers) so SFX bursts never starve or evict BGM streams
 *   - 3D inverse-distance rolloff & stereo panning, pitch resampling, gain, looping
 *   - Clean Android AAudio/OpenSL pause/resume device teardown & atomic mute
 *   - Deterministic headless advancement so Torque streaming loops never stall in CTests
 */
#define _GNU_SOURCE
#include "wwk_host.h"
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MINIAUDIO_IMPLEMENTATION
#define MA_NO_FLAC
#define MA_NO_MP3
#define MA_NO_WAV
#define MA_NO_VORBIS
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#define MA_NO_DECODING
#ifdef WW_ANDROID_APP
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_AAUDIO
#define MA_ENABLE_OPENSL
#endif
#include "miniaudio.h"

/* OpenAL 1.1 Constants */
#define AL_NONE                     0
#define AL_FALSE                    0
#define AL_TRUE                     1
#define AL_SOURCE_RELATIVE          0x0202
#define AL_PITCH                    0x1003
#define AL_POSITION                 0x1004
#define AL_DIRECTION                0x1005
#define AL_VELOCITY                 0x1006
#define AL_LOOPING                  0x1007
#define AL_BUFFER                   0x1009
#define AL_GAIN                     0x100A
#define AL_MIN_GAIN                 0x100D
#define AL_MAX_GAIN                 0x100E
#define AL_ORIENTATION              0x100F
#define AL_SOURCE_STATE             0x1010
#define AL_INITIAL                  0x1011
#define AL_PLAYING                  0x1012
#define AL_PAUSED                   0x1013
#define AL_STOPPED                  0x1014
#define AL_BUFFERS_QUEUED           0x1015
#define AL_BUFFERS_PROCESSED        0x1016
#define AL_REFERENCE_DISTANCE       0x1020
#define AL_ROLLOFF_FACTOR           0x1021
#define AL_MAX_DISTANCE             0x1023
#define AL_SOURCE_TYPE              0x1027
#define AL_STATIC                   0x1028
#define AL_STREAMING                0x1029
#define AL_UNDETERMINED             0x1030
#define AL_FORMAT_MONO8             0x1100
#define AL_FORMAT_MONO16            0x1101
#define AL_FORMAT_STEREO8           0x1102
#define AL_FORMAT_STEREO16          0x1103
#define AL_FREQUENCY                0x2001
#define AL_BITS                     0x2002
#define AL_CHANNELS                 0x2003
#define AL_SIZE                     0x2004
#define AL_NO_ERROR                 0
#define AL_VENDOR                   0xB001
#define AL_VERSION                  0xB002
#define AL_RENDERER                 0xB003
#define AL_EXTENSIONS               0xB004
#define AL_DOPPLER_FACTOR           0xC000
#define AL_DOPPLER_VELOCITY         0xC001
#define AL_DISTANCE_MODEL           0xD000

#define WWK_AL_MAX_BUFFERS 2048
#define WWK_AL_MAX_SOURCES 128
#define WWK_AL_MAX_QUEUE   32
#define WWK_AL_MIX_FRAMES  4096

typedef struct {
    bool used;
    int16_t* pcm;
    uint32_t frames;
    uint32_t channels;
    uint32_t sample_rate;
    uint32_t orig_bits;
    uint32_t orig_size;
} WWKAlBuffer;

typedef struct {
    bool used;
    int state;             // AL_INITIAL / PLAYING / PAUSED / STOPPED
    bool looping;
    bool relative;
    bool is_streaming;
    uint32_t static_buf;   // 1-based buffer ID for static playback
    uint32_t queue[WWK_AL_MAX_QUEUE];
    int queue_count;
    int queue_cur;         // Index currently playing in queue[]
    int queue_processed;   // Completed entries at front of queue[]
    double play_pos;       // Sample-frame cursor in current buffer
    float gain;
    float min_gain;
    float max_gain;
    float pitch;
    float pos[3];
    float ref_dist;
    float rolloff;
    float max_dist;
} WWKAlSource;

typedef struct {
    ma_device device;
    bool device_started;
    bool headless_null;
    bool device_open;
    bool context_active;
    pthread_mutex_t lock;
    pthread_mutex_t dev_lock;
    WWKAlBuffer buffers[WWK_AL_MAX_BUFFERS];
    WWKAlSource sources[WWK_AL_MAX_SOURCES];
    float listener_gain;
    float listener_pos[3];
    float listener_ori[6]; // at(3), up(3)
    float doppler_factor;
    float doppler_vel;
    int distance_model;
    int last_err;
    uint32_t str_va[5];
    atomic_bool muted;
    atomic_bool paused;
    float mix_buf[WWK_AL_MIX_FRAMES * 2]; // Heap-resident mixer buffer (avoids 32 KB AAudio stack frame!)
} WWKAlState;

static inline WWKAlState* al_st(WWProcess* p) {
    return (WWKAlState*)p->audio_state;
}

static inline void fpu_push_val(CpuContext* c, double v) {
    c->st_top = (c->st_top - 1) & 7;
    c->st[c->st_top] = v;
}

static void al_mix_frames_internal(WWKAlState* a, int16_t* out, uint32_t frame_count) {
    memset(out, 0, (size_t)frame_count * 2u * sizeof(int16_t));
    if (!a || atomic_load(&a->muted) || atomic_load(&a->paused) || !a->context_active) return;

    if (frame_count > WWK_AL_MIX_FRAMES) frame_count = WWK_AL_MIX_FRAMES;

    pthread_mutex_lock(&a->lock);
    float* mix = a->mix_buf;
    memset(mix, 0, (size_t)frame_count * 2u * sizeof(float));
    float master = a->listener_gain;
    if (master < 0.0f) master = 0.0f;
    if (master > 2.0f) master = 2.0f;

    // Right vector = cross(at, up) for 3D stereo panning
    float ax = a->listener_ori[0], ay = a->listener_ori[1], az = a->listener_ori[2];
    float ux = a->listener_ori[3], uy = a->listener_ori[4], uz = a->listener_ori[5];
    float rx = ay * uz - az * uy;
    float ry = az * ux - ax * uz;
    float rz = ax * uy - ay * ux;
    float rl = sqrtf(rx * rx + ry * ry + rz * rz);
    if (rl > 1e-5f) { rx /= rl; ry /= rl; rz /= rl; } else { rx = 1.0f; ry = 0.0f; rz = 0.0f; }

    for (int i = 1; i < WWK_AL_MAX_SOURCES; i++) {
        WWKAlSource* s = &a->sources[i];
        if (!s->used || s->state != AL_PLAYING) continue;

        float vol = s->gain * master;
        float pan = 0.0f;
        if (!s->relative) {
            float dx = s->pos[0] - a->listener_pos[0];
            float dy = s->pos[1] - a->listener_pos[1];
            float dz = s->pos[2] - a->listener_pos[2];
            float dist = sqrtf(dx * dx + dy * dy + dz * dz);
            float refd = s->ref_dist > 0.01f ? s->ref_dist : 1.0f;
            float roll = s->rolloff >= 0.0f ? s->rolloff : 1.0f;
            if (dist > s->max_dist && s->max_dist > refd) dist = s->max_dist;
            float denom = refd + roll * (dist > refd ? (dist - refd) : 0.0f);
            float atten = denom > 1e-4f ? (refd / denom) : 1.0f;
            if (atten > 1.0f) atten = 1.0f;
            vol *= atten;
            if (dist > 1e-4f) {
                pan = (dx * rx + dy * ry + dz * rz) / dist;
                if (pan < -0.85f) pan = -0.85f;
                if (pan >  0.85f) pan =  0.85f;
            }
        }
        if (vol < s->min_gain) vol = s->min_gain;
        if (vol > s->max_gain) vol = s->max_gain;
        float gL = vol * (pan > 0.0f ? (1.0f - pan) : 1.0f);
        float gR = vol * (pan < 0.0f ? (1.0f + pan) : 1.0f);
        float pitch = (isfinite(s->pitch) && s->pitch >= 0.05f && s->pitch <= 8.0f) ? s->pitch : 1.0f;

        for (uint32_t f = 0; f < frame_count; f++) {
            uint32_t bid = 0;
            if (s->queue_count > 0) {
                if (s->queue_cur >= s->queue_count) {
                    if (s->looping) {
                        s->queue_cur = 0;
                        s->queue_processed = 0;
                        s->play_pos = 0.0;
                    } else {
                        s->state = AL_STOPPED;
                        break;
                    }
                }
                bid = s->queue[s->queue_cur];
            } else {
                bid = s->static_buf;
            }
            if (bid == 0 || bid >= WWK_AL_MAX_BUFFERS || !a->buffers[bid].used || !a->buffers[bid].pcm || a->buffers[bid].frames == 0) {
                if (s->queue_count > 0) {
                    s->queue_cur++;
                    if (s->queue_processed < s->queue_cur) s->queue_processed = s->queue_cur;
                    s->play_pos = 0.0;
                    continue;
                }
                s->state = AL_STOPPED;
                break;
            }
            WWKAlBuffer* buf = &a->buffers[bid];
            if (!isfinite(s->play_pos) || s->play_pos < 0.0) s->play_pos = 0.0;
            uint32_t idx = (uint32_t)s->play_pos;
            if (idx >= buf->frames) {
                if (s->queue_count > 0) {
                    s->play_pos -= (double)buf->frames;
                    if (s->play_pos < 0.0) s->play_pos = 0.0;
                    s->queue_cur++;
                    if (s->queue_processed < s->queue_cur) s->queue_processed = s->queue_cur;
                    continue;
                } else if (s->looping) {
                    s->play_pos = fmod(s->play_pos, (double)buf->frames);
                    idx = (uint32_t)s->play_pos;
                } else {
                    s->state = AL_STOPPED;
                    s->play_pos = 0.0;
                    break;
                }
            }
            uint32_t ch = buf->channels;
            float sL = (float)buf->pcm[idx * ch] * (1.0f / 32768.0f);
            float sR = (ch >= 2) ? ((float)buf->pcm[idx * ch + 1] * (1.0f / 32768.0f)) : sL;
            mix[f * 2]     += sL * gL;
            mix[f * 2 + 1] += sR * gR;
            s->play_pos += ((double)buf->sample_rate * (double)pitch) / 44100.0;
        }
    }
    for (uint32_t i = 0; i < frame_count * 2u; i++) {
        float v = mix[i];
        if (v >  1.0f) v =  1.0f;
        if (v < -1.0f) v = -1.0f;
        out[i] = (int16_t)(v * 32767.0f);
    }
    pthread_mutex_unlock(&a->lock);
}

static void al_mixer_cb(ma_device* dev, void* output, const void* input, ma_uint32 frame_count) {
    (void)input;
    al_mix_frames_internal((WWKAlState*)dev->pUserData, (int16_t*)output, (uint32_t)frame_count);
}

float wwk_al_mix_headless(WWProcess* p, uint32_t frame_count) {
    WWKAlState* a = al_st(p);
    if (!a || frame_count == 0u) return 0.0f;
    if (frame_count > WWK_AL_MIX_FRAMES) frame_count = WWK_AL_MIX_FRAMES;
    int16_t pcm[WWK_AL_MIX_FRAMES * 2];
    al_mix_frames_internal(a, pcm, frame_count);
    double sum_sq = 0.0;
    uint32_t n = frame_count * 2u;
    for (uint32_t i = 0; i < n; i++) {
        double s = (double)pcm[i] / 32768.0;
        sum_sq += s * s;
    }
    return (float)sqrt(sum_sq / (double)n);
}

static void al_open_device_locked(WWKAlState* a) {
    if (!a || a->headless_null || a->device_started) return;
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_s16;
    cfg.playback.channels = 2;
    cfg.sampleRate = 44100;
    cfg.dataCallback = al_mixer_cb;
    cfg.pUserData = a;
    if (ma_device_init(NULL, &cfg, &a->device) == MA_SUCCESS) {
        if (ma_device_start(&a->device) == MA_SUCCESS) {
            a->device_started = true;
        } else {
            ma_device_uninit(&a->device);
        }
    }
}

static void al_close_device_locked(WWKAlState* a) {
    if (!a || !a->device_started) return;
    ma_device_uninit(&a->device);
    a->device_started = false;
}

void wwk_al_init(WWProcess* p) {
    WWKAlState* a = (WWKAlState*)calloc(1, sizeof(WWKAlState));
    p->audio_state = a;
    if (!a) return;
    pthread_mutex_init(&a->lock, NULL);
    pthread_mutex_init(&a->dev_lock, NULL);
    a->listener_gain = 1.0f;
    a->listener_ori[2] = -1.0f; // at = (0, 0, -1)
    a->listener_ori[4] =  1.0f; // up = (0, 1, 0)
    a->doppler_factor = 1.0f;
    a->doppler_vel = 343.3f;
    a->distance_model = 0xD002; // AL_INVERSE_DISTANCE_CLAMPED
    a->headless_null = p->headless_fast || (getenv("WW_NO_AUDIO") != NULL);
}

void wwk_al_shutdown(WWProcess* p) {
    WWKAlState* a = al_st(p);
    if (!a) return;
    pthread_mutex_lock(&a->dev_lock);
    al_close_device_locked(a);
    pthread_mutex_unlock(&a->dev_lock);
    pthread_mutex_lock(&a->lock);
    for (int i = 0; i < WWK_AL_MAX_BUFFERS; i++) {
        free(a->buffers[i].pcm);
        a->buffers[i].pcm = NULL;
    }
    pthread_mutex_unlock(&a->lock);
    pthread_mutex_destroy(&a->lock);
    pthread_mutex_destroy(&a->dev_lock);
    free(a);
    p->audio_state = NULL;
}

void wwk_al_set_paused(WWProcess* p, bool paused) {
    WWKAlState* a = al_st(p);
    if (!a) return;
    atomic_store(&a->paused, paused);
    pthread_mutex_lock(&a->dev_lock);
    if (paused) {
        al_close_device_locked(a);
    } else if (a->context_active && !a->headless_null) {
        al_open_device_locked(a);
    }
    pthread_mutex_unlock(&a->dev_lock);
}

void wwk_al_set_muted(WWProcess* p, bool muted) {
    WWKAlState* a = al_st(p);
    if (a) atomic_store(&a->muted, muted);
    p->muted = muted;
}

/* ---- OpenAL 1.1 __cdecl Handlers ----------------------------------- */

#define AL_FN(nm) static void nm(WWProcess* p)
#define C (&p->cpu)
#define U(i) arg_u32(C, i)
#define I(i) ((int32_t)arg_u32(C, i))
#define F(i) arg_f32(C, i)
#define RETC(v) ret_cdecl(C, (uint32_t)(v))

/* Context / Device API (alc*) */
AL_FN(w_alcOpenDevice) {
    WWKAlState* a = al_st(p);
    if (a) {
        a->headless_null = p->headless_fast || (getenv("WW_NO_AUDIO") != NULL);
        a->device_open = true;
    }
    RETC(0x000A0001u);
}
AL_FN(w_alcCloseDevice) {
    WWKAlState* a = al_st(p);
    if (a) {
        pthread_mutex_lock(&a->dev_lock);
        al_close_device_locked(a);
        a->device_open = false;
        pthread_mutex_unlock(&a->dev_lock);
    }
    RETC(1u);
}
AL_FN(w_alcCreateContext) {
    WWKAlState* a = al_st(p);
    if (a) {
        a->context_active = true;
        pthread_mutex_lock(&a->dev_lock);
        if (!atomic_load(&a->paused)) al_open_device_locked(a);
        pthread_mutex_unlock(&a->dev_lock);
    }
    RETC(0x000A1001u);
}
AL_FN(w_alcMakeContextCurrent) {
    WWKAlState* a = al_st(p);
    if (a) a->context_active = (U(0) != 0);
    RETC(1u);
}
AL_FN(w_alcDestroyContext) {
    WWKAlState* a = al_st(p);
    if (a) a->context_active = false;
    RETC(0u);
}
AL_FN(w_alcGetCurrentContext) {
    WWKAlState* a = al_st(p);
    RETC((a && a->context_active) ? 0x000A1001u : 0u);
}
AL_FN(w_alcGetContextsDevice) { RETC(0x000A0001u); }
AL_FN(w_alcProcessContext)    { RETC(0u); }
AL_FN(w_alcSuspendContext)    { RETC(0u); }
AL_FN(w_alcGetError)          { RETC(0u); }

/* Buffers */
AL_FN(w_alGenBuffers) {
    WWKAlState* a = al_st(p);
    int32_t n = I(0);
    uint32_t out_va = U(1);
    if (a && out_va && n > 0) {
        for (int i = 0; i < n; i++) mem_wr32(C->mem, out_va + (uint32_t)i * 4u, 0u);
        pthread_mutex_lock(&a->lock);
        int made = 0;
        for (int i = 1; i < WWK_AL_MAX_BUFFERS && made < n; i++) {
            if (!a->buffers[i].used) {
                memset(&a->buffers[i], 0, sizeof(WWKAlBuffer));
                a->buffers[i].used = true;
                mem_wr32(C->mem, out_va + (uint32_t)made * 4u, (uint32_t)i);
                made++;
            }
        }
        if (made < n) a->last_err = 0xA005; // AL_OUT_OF_MEMORY
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alDeleteBuffers) {
    WWKAlState* a = al_st(p);
    int32_t n = I(0);
    uint32_t in_va = U(1);
    if (a && in_va && n > 0) {
        pthread_mutex_lock(&a->lock);
        for (int i = 0; i < n; i++) {
            uint32_t id = mem_rd32(C->mem, in_va + (uint32_t)i * 4u);
            if (id > 0 && id < WWK_AL_MAX_BUFFERS && a->buffers[id].used) {
                free(a->buffers[id].pcm);
                memset(&a->buffers[id], 0, sizeof(WWKAlBuffer));
            }
        }
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alIsBuffer) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0);
    RETC((a && id > 0 && id < WWK_AL_MAX_BUFFERS && a->buffers[id].used) ? AL_TRUE : AL_FALSE);
}
AL_FN(w_alBufferData) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), fmt = U(1), data_va = U(2), size = U(3), freq = U(4);
    if (a && id > 0 && id < WWK_AL_MAX_BUFFERS && a->buffers[id].used && data_va && size > 0) {
        uint32_t ch = (fmt == AL_FORMAT_STEREO8 || fmt == AL_FORMAT_STEREO16) ? 2u : 1u;
        uint32_t bits = (fmt == AL_FORMAT_MONO8 || fmt == AL_FORMAT_STEREO8) ? 8u : 16u;
        uint32_t bytes_per_frame = ch * (bits / 8u);
        uint32_t frames = bytes_per_frame ? (size / bytes_per_frame) : 0;
        int16_t* pcm = frames ? (int16_t*)malloc((size_t)frames * (size_t)ch * sizeof(int16_t)) : NULL;
        if (pcm) {
            const uint8_t* src = C->mem + data_va;
            if (bits == 16u) {
                memcpy(pcm, src, (size_t)frames * (size_t)ch * 2u);
            } else {
                for (size_t i = 0; i < (size_t)frames * (size_t)ch; i++) {
                    pcm[i] = (int16_t)(((int)src[i] - 128) << 8);
                }
            }
            pthread_mutex_lock(&a->lock);
            free(a->buffers[id].pcm);
            a->buffers[id].pcm = pcm;
            a->buffers[id].frames = frames;
            a->buffers[id].channels = ch;
            a->buffers[id].sample_rate = freq ? freq : 22050u;
            a->buffers[id].orig_bits = bits;
            a->buffers[id].orig_size = size;
            pthread_mutex_unlock(&a->lock);
        }
    }
    RETC(0u);
}
AL_FN(w_alGetBufferi) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1), out_va = U(2);
    if (a && out_va && id > 0 && id < WWK_AL_MAX_BUFFERS && a->buffers[id].used) {
        int32_t v = 0;
        if (param == AL_FREQUENCY) v = (int32_t)a->buffers[id].sample_rate;
        else if (param == AL_BITS) v = (int32_t)a->buffers[id].orig_bits;
        else if (param == AL_CHANNELS) v = (int32_t)a->buffers[id].channels;
        else if (param == AL_SIZE) v = (int32_t)a->buffers[id].orig_size;
        mem_wr32(C->mem, out_va, (uint32_t)v);
    }
    RETC(0u);
}
AL_FN(w_alGetBufferf) {
    uint32_t out_va = U(2);
    if (out_va) mem_wr_f32(C->mem, out_va, 0.0f);
    RETC(0u);
}

/* Sources */
AL_FN(w_alGenSources) {
    WWKAlState* a = al_st(p);
    int32_t n = I(0);
    uint32_t out_va = U(1);
    if (a && out_va && n > 0) {
        for (int i = 0; i < n; i++) mem_wr32(C->mem, out_va + (uint32_t)i * 4u, 0u);
        pthread_mutex_lock(&a->lock);
        int made = 0;
        for (int i = 1; i < WWK_AL_MAX_SOURCES && made < n; i++) {
            if (!a->sources[i].used) {
                WWKAlSource* s = &a->sources[i];
                memset(s, 0, sizeof(*s));
                s->used = true;
                s->state = AL_INITIAL;
                s->gain = 1.0f;
                s->min_gain = 0.0f;
                s->max_gain = 1.0f;
                s->pitch = 1.0f;
                s->ref_dist = 1.0f;
                s->rolloff = 1.0f;
                s->max_dist = 1e6f;
                mem_wr32(C->mem, out_va + (uint32_t)made * 4u, (uint32_t)i);
                made++;
            }
        }
        if (made < n) a->last_err = 0xA005;
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alDeleteSources) {
    WWKAlState* a = al_st(p);
    int32_t n = I(0);
    uint32_t in_va = U(1);
    if (a && in_va && n > 0) {
        pthread_mutex_lock(&a->lock);
        for (int i = 0; i < n; i++) {
            uint32_t id = mem_rd32(C->mem, in_va + (uint32_t)i * 4u);
            if (id > 0 && id < WWK_AL_MAX_SOURCES) memset(&a->sources[id], 0, sizeof(WWKAlSource));
        }
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alIsSource) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0);
    RETC((a && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) ? AL_TRUE : AL_FALSE);
}
AL_FN(w_alSourcei) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1);
    int32_t val = I(2);
    if (a && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) {
        pthread_mutex_lock(&a->lock);
        WWKAlSource* s = &a->sources[id];
        if (param == AL_BUFFER) {
            s->static_buf = (uint32_t)val;
            s->queue_count = 0;
            s->queue_cur = 0;
            s->queue_processed = 0;
            s->is_streaming = false;
            s->play_pos = 0.0;
        } else if (param == AL_LOOPING) {
            s->looping = (val != 0);
        } else if (param == AL_SOURCE_RELATIVE) {
            s->relative = (val != 0);
        }
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alSourcef) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1);
    float val = F(2);
    if (a && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) {
        pthread_mutex_lock(&a->lock);
        WWKAlSource* s = &a->sources[id];
        if (param == AL_GAIN) s->gain = val;
        else if (param == AL_MIN_GAIN) s->min_gain = val;
        else if (param == AL_MAX_GAIN) s->max_gain = val;
        else if (param == AL_PITCH) s->pitch = val;
        else if (param == AL_REFERENCE_DISTANCE) s->ref_dist = val;
        else if (param == AL_ROLLOFF_FACTOR) s->rolloff = val;
        else if (param == AL_MAX_DISTANCE) s->max_dist = val;
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alSource3f) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1);
    if (a && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used && param == AL_POSITION) {
        pthread_mutex_lock(&a->lock);
        a->sources[id].pos[0] = F(2);
        a->sources[id].pos[1] = F(3);
        a->sources[id].pos[2] = F(4);
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alSourcefv) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1), va = U(2);
    if (a && va && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used && param == AL_POSITION) {
        pthread_mutex_lock(&a->lock);
        a->sources[id].pos[0] = mem_rd_f32(C->mem, va + 0u);
        a->sources[id].pos[1] = mem_rd_f32(C->mem, va + 4u);
        a->sources[id].pos[2] = mem_rd_f32(C->mem, va + 8u);
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alGetSourcei) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1), out_va = U(2);
    if (a && out_va && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) {
        pthread_mutex_lock(&a->lock);
        WWKAlSource* s = &a->sources[id];
        if (a->headless_null && s->state == AL_PLAYING) {
            // Advance virtual playback cleanly in headless mode so Torque never stalls
            if (s->queue_count > 0 && s->queue_processed < s->queue_count) {
                s->queue_processed++;
                s->queue_cur = s->queue_processed;
                if (s->queue_cur >= s->queue_count && !s->looping) s->state = AL_STOPPED;
            } else if (!s->looping) {
                s->state = AL_STOPPED;
            }
        }
        int32_t v = 0;
        if (param == AL_SOURCE_STATE) v = s->state;
        else if (param == AL_BUFFERS_QUEUED) v = s->queue_count;
        else if (param == AL_BUFFERS_PROCESSED) v = s->queue_processed;
        else if (param == AL_BUFFER) v = (int32_t)(s->queue_count > 0 ? s->queue[0] : s->static_buf);
        else if (param == AL_LOOPING) v = s->looping ? AL_TRUE : AL_FALSE;
        else if (param == AL_SOURCE_RELATIVE) v = s->relative ? AL_TRUE : AL_FALSE;
        else if (param == AL_SOURCE_TYPE) v = s->is_streaming ? AL_STREAMING : (s->static_buf ? AL_STATIC : AL_UNDETERMINED);
        mem_wr32(C->mem, out_va, (uint32_t)v);
        pthread_mutex_unlock(&a->lock);
    } else if (out_va) {
        mem_wr32(C->mem, out_va, 0u);
    }
    RETC(0u);
}
AL_FN(w_alGetSourcef) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1), out_va = U(2);
    if (a && out_va && id > 0 && id < WWK_AL_MAX_SOURCES) {
        pthread_mutex_lock(&a->lock);
        float v = 0.0f;
        if (a->sources[id].used) {
            WWKAlSource* s = &a->sources[id];
            if (param == AL_GAIN) v = s->gain;
            else if (param == AL_MIN_GAIN) v = s->min_gain;
            else if (param == AL_MAX_GAIN) v = s->max_gain;
            else if (param == AL_PITCH) v = s->pitch;
            else if (param == AL_REFERENCE_DISTANCE) v = s->ref_dist;
            else if (param == AL_ROLLOFF_FACTOR) v = s->rolloff;
            else if (param == AL_MAX_DISTANCE) v = s->max_dist;
        }
        pthread_mutex_unlock(&a->lock);
        mem_wr_f32(C->mem, out_va, v);
    }
    RETC(0u);
}
AL_FN(w_alGetSourcefv) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), param = U(1), out_va = U(2);
    if (a && out_va && id > 0 && id < WWK_AL_MAX_SOURCES && param == AL_POSITION) {
        pthread_mutex_lock(&a->lock);
        float px = a->sources[id].used ? a->sources[id].pos[0] : 0.0f;
        float py = a->sources[id].used ? a->sources[id].pos[1] : 0.0f;
        float pz = a->sources[id].used ? a->sources[id].pos[2] : 0.0f;
        pthread_mutex_unlock(&a->lock);
        mem_wr_f32(C->mem, out_va + 0u, px);
        mem_wr_f32(C->mem, out_va + 4u, py);
        mem_wr_f32(C->mem, out_va + 8u, pz);
    }
    RETC(0u);
}

static void src_play_id(WWKAlState* a, uint32_t id) {
    if (!a || id == 0 || id >= WWK_AL_MAX_SOURCES || !a->sources[id].used) return;
    WWKAlSource* s = &a->sources[id];
    if (s->state == AL_STOPPED || s->state == AL_INITIAL) {
        s->play_pos = 0.0;
        if (s->queue_count > 0 && s->queue_cur >= s->queue_count) {
            s->queue_cur = 0;
            s->queue_processed = 0;
        }
    }
    s->state = AL_PLAYING;
}
static void src_stop_id(WWKAlState* a, uint32_t id) {
    if (!a || id == 0 || id >= WWK_AL_MAX_SOURCES || !a->sources[id].used) return;
    WWKAlSource* s = &a->sources[id];
    s->state = AL_STOPPED;
    s->play_pos = 0.0;
    s->queue_cur = s->queue_count;
    s->queue_processed = s->queue_count;
}
static void src_pause_id(WWKAlState* a, uint32_t id) {
    if (!a || id == 0 || id >= WWK_AL_MAX_SOURCES || !a->sources[id].used) return;
    if (a->sources[id].state == AL_PLAYING) a->sources[id].state = AL_PAUSED;
}
static void src_rewind_id(WWKAlState* a, uint32_t id) {
    if (!a || id == 0 || id >= WWK_AL_MAX_SOURCES || !a->sources[id].used) return;
    a->sources[id].state = AL_INITIAL;
    a->sources[id].play_pos = 0.0;
    a->sources[id].queue_cur = 0;
    a->sources[id].queue_processed = 0;
}

AL_FN(w_alSourcePlay)   { WWKAlState* a = al_st(p); if (a) { pthread_mutex_lock(&a->lock); src_play_id(a, U(0)); pthread_mutex_unlock(&a->lock); } RETC(0u); }
AL_FN(w_alSourceStop)   { WWKAlState* a = al_st(p); if (a) { pthread_mutex_lock(&a->lock); src_stop_id(a, U(0)); pthread_mutex_unlock(&a->lock); } RETC(0u); }
AL_FN(w_alSourcePause)  { WWKAlState* a = al_st(p); if (a) { pthread_mutex_lock(&a->lock); src_pause_id(a, U(0)); pthread_mutex_unlock(&a->lock); } RETC(0u); }
AL_FN(w_alSourceRewind) { WWKAlState* a = al_st(p); if (a) { pthread_mutex_lock(&a->lock); src_rewind_id(a, U(0)); pthread_mutex_unlock(&a->lock); } RETC(0u); }
AL_FN(w_alSourcePlayv) {
    WWKAlState* a = al_st(p); int32_t n = I(0); uint32_t va = U(1);
    if (a && va && n > 0) { pthread_mutex_lock(&a->lock); for (int i = 0; i < n; i++) src_play_id(a, mem_rd32(C->mem, va + (uint32_t)i * 4u)); pthread_mutex_unlock(&a->lock); }
    RETC(0u);
}
AL_FN(w_alSourceStopv) {
    WWKAlState* a = al_st(p); int32_t n = I(0); uint32_t va = U(1);
    if (a && va && n > 0) { pthread_mutex_lock(&a->lock); for (int i = 0; i < n; i++) src_stop_id(a, mem_rd32(C->mem, va + (uint32_t)i * 4u)); pthread_mutex_unlock(&a->lock); }
    RETC(0u);
}
AL_FN(w_alSourcePausev) {
    WWKAlState* a = al_st(p); int32_t n = I(0); uint32_t va = U(1);
    if (a && va && n > 0) { pthread_mutex_lock(&a->lock); for (int i = 0; i < n; i++) src_pause_id(a, mem_rd32(C->mem, va + (uint32_t)i * 4u)); pthread_mutex_unlock(&a->lock); }
    RETC(0u);
}
AL_FN(w_alSourceRewindv) {
    WWKAlState* a = al_st(p); int32_t n = I(0); uint32_t va = U(1);
    if (a && va && n > 0) { pthread_mutex_lock(&a->lock); for (int i = 0; i < n; i++) src_rewind_id(a, mem_rd32(C->mem, va + (uint32_t)i * 4u)); pthread_mutex_unlock(&a->lock); }
    RETC(0u);
}

AL_FN(w_alSourceQueueBuffers) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), in_va = U(2);
    int32_t n = I(1);
    if (a && in_va && n > 0 && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) {
        pthread_mutex_lock(&a->lock);
        WWKAlSource* s = &a->sources[id];
        s->is_streaming = true;
        s->static_buf = 0;
        for (int i = 0; i < n && s->queue_count < WWK_AL_MAX_QUEUE; i++) {
            s->queue[s->queue_count++] = mem_rd32(C->mem, in_va + (uint32_t)i * 4u);
        }
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alSourceUnqueueBuffers) {
    WWKAlState* a = al_st(p);
    uint32_t id = U(0), out_va = U(2);
    int32_t n = I(1);
    if (a && n > 0 && id > 0 && id < WWK_AL_MAX_SOURCES && a->sources[id].used) {
        pthread_mutex_lock(&a->lock);
        WWKAlSource* s = &a->sources[id];
        int take = n;
        if (take > s->queue_processed) take = s->queue_processed;
        if (take > s->queue_count) take = s->queue_count;
        for (int i = 0; i < take; i++) {
            if (out_va) mem_wr32(C->mem, out_va + (uint32_t)i * 4u, s->queue[i]);
        }
        int rem = s->queue_count - take;
        if (rem > 0) memmove(&s->queue[0], &s->queue[take], (size_t)rem * sizeof(uint32_t));
        s->queue_count = rem;
        s->queue_cur -= take; if (s->queue_cur < 0) s->queue_cur = 0;
        s->queue_processed -= take; if (s->queue_processed < 0) s->queue_processed = 0;
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}

/* Listener */
AL_FN(w_alListenerf) {
    WWKAlState* a = al_st(p);
    if (a && U(0) == AL_GAIN) {
        pthread_mutex_lock(&a->lock);
        a->listener_gain = F(1);
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alListeneri) { RETC(0u); }
AL_FN(w_alListener3f) {
    WWKAlState* a = al_st(p);
    if (a && U(0) == AL_POSITION) {
        pthread_mutex_lock(&a->lock);
        a->listener_pos[0] = F(1); a->listener_pos[1] = F(2); a->listener_pos[2] = F(3);
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alListenerfv) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0), va = U(1);
    if (a && va) {
        pthread_mutex_lock(&a->lock);
        if (param == AL_POSITION) {
            a->listener_pos[0] = mem_rd_f32(C->mem, va + 0u);
            a->listener_pos[1] = mem_rd_f32(C->mem, va + 4u);
            a->listener_pos[2] = mem_rd_f32(C->mem, va + 8u);
        } else if (param == AL_ORIENTATION) {
            for (int i = 0; i < 6; i++) a->listener_ori[i] = mem_rd_f32(C->mem, va + (uint32_t)i * 4u);
        }
        pthread_mutex_unlock(&a->lock);
    }
    RETC(0u);
}
AL_FN(w_alGetListenerf) {
    WWKAlState* a = al_st(p);
    uint32_t va = U(1);
    if (a && va) mem_wr_f32(C->mem, va, U(0) == AL_GAIN ? a->listener_gain : 0.0f);
    RETC(0u);
}
AL_FN(w_alGetListeneri) {
    uint32_t va = U(1);
    if (va) mem_wr32(C->mem, va, 0u);
    RETC(0u);
}
AL_FN(w_alGetListener3f) {
    WWKAlState* a = al_st(p);
    uint32_t v1 = U(1), v2 = U(2), v3 = U(3);
    if (a && U(0) == AL_POSITION) {
        if (v1) mem_wr_f32(C->mem, v1, a->listener_pos[0]);
        if (v2) mem_wr_f32(C->mem, v2, a->listener_pos[1]);
        if (v3) mem_wr_f32(C->mem, v3, a->listener_pos[2]);
    }
    RETC(0u);
}
AL_FN(w_alGetListenerfv) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0), va = U(1);
    if (a && va) {
        if (param == AL_POSITION) {
            for (int i = 0; i < 3; i++) mem_wr_f32(C->mem, va + (uint32_t)i * 4u, a->listener_pos[i]);
        } else if (param == AL_ORIENTATION) {
            for (int i = 0; i < 6; i++) mem_wr_f32(C->mem, va + (uint32_t)i * 4u, a->listener_ori[i]);
        }
    }
    RETC(0u);
}

/* Global state / Strings / Extensions */
AL_FN(w_alEnable)          { RETC(0u); }
AL_FN(w_alDisable)         { RETC(0u); }
AL_FN(w_alIsEnabled)       { RETC(AL_FALSE); }
AL_FN(w_alDistanceModel)   { WWKAlState* a = al_st(p); if (a) a->distance_model = I(0); RETC(0u); }
AL_FN(w_alDopplerFactor)   { WWKAlState* a = al_st(p); if (a) a->doppler_factor = F(0); RETC(0u); }
AL_FN(w_alDopplerVelocity) { WWKAlState* a = al_st(p); if (a) a->doppler_vel = F(0); RETC(0u); }
AL_FN(w_alGetError) {
    WWKAlState* a = al_st(p);
    int e = a ? a->last_err : 0;
    if (a) a->last_err = 0;
    RETC(e);
}
AL_FN(w_alGetBoolean)   { RETC(AL_FALSE); }
AL_FN(w_alGetBooleanv)  { uint32_t va = U(1); if (va) mem_wr8(C->mem, va, 0u); RETC(0u); }
AL_FN(w_alGetInteger) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0);
    RETC((a && param == AL_DISTANCE_MODEL) ? a->distance_model : 0);
}
AL_FN(w_alGetIntegerv) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0), va = U(1);
    if (va) mem_wr32(C->mem, va, (a && param == AL_DISTANCE_MODEL) ? (uint32_t)a->distance_model : 0u);
    RETC(0u);
}
AL_FN(w_alGetFloat) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0);
    double v = 0.0;
    if (a) {
        if (param == AL_DOPPLER_FACTOR) v = a->doppler_factor;
        else if (param == AL_DOPPLER_VELOCITY) v = a->doppler_vel;
    }
    fpu_push_val(C, v);
    RETC(0u);
}
AL_FN(w_alGetFloatv) {
    uint32_t va = U(1);
    if (va) mem_wr_f32(C->mem, va, 0.0f);
    RETC(0u);
}
AL_FN(w_alGetDouble) {
    fpu_push_val(C, 0.0);
    RETC(0u);
}
AL_FN(w_alGetDoublev) {
    uint32_t va = U(1);
    if (va) mem_wr_f64(C->mem, va, 0.0);
    RETC(0u);
}
AL_FN(w_alGetString) {
    WWKAlState* a = al_st(p);
    uint32_t param = U(0);
    int idx = 0;
    const char* s = "";
    if (param == AL_VENDOR)          { idx = 0; s = "WWKRecomp"; }
    else if (param == AL_VERSION)    { idx = 1; s = "1.1"; }
    else if (param == AL_RENDERER)   { idx = 2; s = "miniaudio"; }
    else if (param == AL_EXTENSIONS) { idx = 3; s = ""; }
    else                             { idx = 4; s = "No Error"; }
    if (a) {
        if (!a->str_va[idx]) {
            a->str_va[idx] = ww_heap_alloc(p, (uint32_t)strlen(s) + 1u, true);
            if (a->str_va[idx]) memcpy(C->mem + a->str_va[idx], s, strlen(s) + 1u);
        }
        RETC(a->str_va[idx]);
    } else {
        RETC(0u);
    }
}
AL_FN(w_alIsExtensionPresent) { RETC(AL_FALSE); }
AL_FN(w_alGetEnumValue)       { RETC(0u); }
AL_FN(w_alGetProcAddress) {
    char nm[128];
    read_cstr(C, U(0), nm, sizeof(nm));
    if (wwk_al_resolve_handler(nm)) {
        RETC(ww_register_thunk(p, "OpenAL32.dll", nm));
    } else {
        RETC(0u);
    }
}

/* ---- Sorted Handler Table (63/63 OpenAL symbols -> O(1) thunk) ----- */

typedef struct {
    const char* name;
    WWThunkHandler fn;
} AlWrapEntry;

static const AlWrapEntry k_al_wraps[] = {
    { "alBufferData", w_alBufferData },
    { "alDeleteBuffers", w_alDeleteBuffers },
    { "alDeleteSources", w_alDeleteSources },
    { "alDisable", w_alDisable },
    { "alDistanceModel", w_alDistanceModel },
    { "alDopplerFactor", w_alDopplerFactor },
    { "alDopplerVelocity", w_alDopplerVelocity },
    { "alEnable", w_alEnable },
    { "alGenBuffers", w_alGenBuffers },
    { "alGenSources", w_alGenSources },
    { "alGetBoolean", w_alGetBoolean },
    { "alGetBooleanv", w_alGetBooleanv },
    { "alGetBufferf", w_alGetBufferf },
    { "alGetBufferi", w_alGetBufferi },
    { "alGetDouble", w_alGetDouble },
    { "alGetDoublev", w_alGetDoublev },
    { "alGetEnumValue", w_alGetEnumValue },
    { "alGetError", w_alGetError },
    { "alGetFloat", w_alGetFloat },
    { "alGetFloatv", w_alGetFloatv },
    { "alGetInteger", w_alGetInteger },
    { "alGetIntegerv", w_alGetIntegerv },
    { "alGetListener3f", w_alGetListener3f },
    { "alGetListenerf", w_alGetListenerf },
    { "alGetListenerfv", w_alGetListenerfv },
    { "alGetListeneri", w_alGetListeneri },
    { "alGetProcAddress", w_alGetProcAddress },
    { "alGetSourcef", w_alGetSourcef },
    { "alGetSourcefv", w_alGetSourcefv },
    { "alGetSourcei", w_alGetSourcei },
    { "alGetString", w_alGetString },
    { "alIsBuffer", w_alIsBuffer },
    { "alIsEnabled", w_alIsEnabled },
    { "alIsExtensionPresent", w_alIsExtensionPresent },
    { "alIsSource", w_alIsSource },
    { "alListener3f", w_alListener3f },
    { "alListenerf", w_alListenerf },
    { "alListenerfv", w_alListenerfv },
    { "alListeneri", w_alListeneri },
    { "alSource3f", w_alSource3f },
    { "alSourcePause", w_alSourcePause },
    { "alSourcePausev", w_alSourcePausev },
    { "alSourcePlay", w_alSourcePlay },
    { "alSourcePlayv", w_alSourcePlayv },
    { "alSourceQueueBuffers", w_alSourceQueueBuffers },
    { "alSourceRewind", w_alSourceRewind },
    { "alSourceRewindv", w_alSourceRewindv },
    { "alSourceStop", w_alSourceStop },
    { "alSourceStopv", w_alSourceStopv },
    { "alSourceUnqueueBuffers", w_alSourceUnqueueBuffers },
    { "alSourcef", w_alSourcef },
    { "alSourcefv", w_alSourcefv },
    { "alSourcei", w_alSourcei },
    { "alcCloseDevice", w_alcCloseDevice },
    { "alcCreateContext", w_alcCreateContext },
    { "alcDestroyContext", w_alcDestroyContext },
    { "alcGetContextsDevice", w_alcGetContextsDevice },
    { "alcGetCurrentContext", w_alcGetCurrentContext },
    { "alcGetError", w_alcGetError },
    { "alcMakeContextCurrent", w_alcMakeContextCurrent },
    { "alcOpenDevice", w_alcOpenDevice },
    { "alcProcessContext", w_alcProcessContext },
    { "alcSuspendContext", w_alcSuspendContext },
};

WWThunkHandler wwk_al_resolve_handler(const char* sym) {
    if (!sym) return NULL;
    const char* s = (sym[0] == '_') ? sym + 1 : sym;
    const unsigned n = (unsigned)(sizeof(k_al_wraps) / sizeof(k_al_wraps[0]));
    unsigned lo = 0, hi = n;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        int cmp = strcmp(s, k_al_wraps[mid].name);
        if (cmp == 0) return k_al_wraps[mid].fn;
        if (cmp < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

bool wwk_al_dynamic_call(WWProcess* p, const char* dll, const char* sym) {
    (void)dll;
    WWThunkHandler fn = wwk_al_resolve_handler(sym);
    if (fn) {
        fn(p);
        return true;
    }
    fprintf(stderr, "[AL] unresolved dynamic import %s!%s\n", dll ? dll : "?", sym ? sym : "?");
    return false;
}
