// video.c - Video playback on top of vdec: raylib texture, audio output and A/V clock
#include "video.h"
#include "vdec.h"
#include "rlgl.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define AUDIO_RATE 48000

struct Video {
    char path[2048];
    char title[512];
    VDec *dec;
    Texture2D tex;
    unsigned char *rgba;
    double clock, last_t, duration;
    double speed;            // playback rate (the audio keeps its pitch)
    bool need_frame;         // show the next decoded frame regardless of the clock (open/seek)
    bool buffering;          // a stream ran dry: the clock waits for data
    bool has_frame;
    // ---- shared with the audio callback, protected by audio_lock
    bool playing;
    float volume;
};

static pthread_mutex_t audio_lock = PTHREAD_MUTEX_INITIALIZER;
static Video *audio_owner;   // the video whose samples feed the audio stream
static AudioStream stream;
static bool audio_ok;

static void audio_callback(void *buffer, unsigned int frames) {
    float *out = buffer;
    int got = 0;
    float vol = 1;
    pthread_mutex_lock(&audio_lock);
    if (audio_owner && audio_owner->playing) {
        got = vdec_read_audio(audio_owner->dec, out, (int)frames);
        vol = audio_owner->volume;
    }
    pthread_mutex_unlock(&audio_lock);
    for (int i = 0; i < got * 2; i++) out[i] *= vol;
    memset(out + got * 2, 0, (frames - got) * 2 * sizeof(float));
}

void video_audio_init(void) {
    InitAudioDevice();
    if (!IsAudioDeviceReady()) return;
    stream = LoadAudioStream(AUDIO_RATE, 32, 2);
    SetAudioStreamCallback(stream, audio_callback);
    PlayAudioStream(stream);
    audio_ok = true;
}

void video_audio_shutdown(void) {
    if (!audio_ok) return;
    StopAudioStream(stream);
    UnloadAudioStream(stream);
    CloseAudioDevice();
    audio_ok = false;
}

Video *video_open(const char *path, char *err, int errlen) {
    VDec *dec = vdec_open(path, AUDIO_RATE, err, errlen);
    if (!dec) return NULL;
    const char *base = strrchr(path, '/');
    char title[512];
    snprintf(title, sizeof(title), "%s", base ? base + 1 : path);
    char *dot = strrchr(title, '.');
    if (dot && dot != title) *dot = '\0';
    return video_wrap(dec, path, title);
}

VDec *video_open_decoder(const char *url, const atomic_bool *cancel, char *err, int errlen) {
    return vdec_open_cancellable(url, AUDIO_RATE, cancel, err, errlen);
}

Video *video_wrap(VDec *dec, const char *path, const char *title) {
    Video *v = calloc(1, sizeof(*v));
    v->dec = dec;
    snprintf(v->path, sizeof(v->path), "%s", path);
    snprintf(v->title, sizeof(v->title), "%s", title);
    v->duration = vdec_duration(dec);
    v->volume = 1.0f;
    v->speed = 1;
    v->need_frame = true;
    v->last_t = GetTime();

    int w = vdec_width(dec), h = vdec_height(dec);
    v->rgba = calloc((size_t)w * h, 4);
    Image img = { .data = v->rgba, .width = w, .height = h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
    v->tex = LoadTextureFromImage(img);
    SetTextureFilter(v->tex, TEXTURE_FILTER_BILINEAR);
    return v;
}

void video_replace_decoder(Video *v, VDec *dec, double t) {
    pthread_mutex_lock(&audio_lock);   // the audio callback reads from v->dec
    VDec *old = v->dec;
    v->dec = dec;
    pthread_mutex_unlock(&audio_lock);
    vdec_close(old);
    int w = vdec_width(dec), h = vdec_height(dec);
    if (w != v->tex.width || h != v->tex.height) {
        UnloadTexture(v->tex);
        free(v->rgba);
        v->rgba = calloc((size_t)w * h, 4);
        Image img = { .data = v->rgba, .width = w, .height = h, .mipmaps = 1, .format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8 };
        v->tex = LoadTextureFromImage(img);
        SetTextureFilter(v->tex, TEXTURE_FILTER_BILINEAR);
        v->has_frame = false;
    }
    if (vdec_duration(dec) > 0) v->duration = vdec_duration(dec);
    vdec_set_speed(dec, v->speed);
    video_seek(v, t);
}

void video_close(Video *v) {
    if (!v) return;
    pthread_mutex_lock(&audio_lock);
    if (audio_owner == v) audio_owner = NULL;
    pthread_mutex_unlock(&audio_lock);
    vdec_close(v->dec);
    UnloadTexture(v->tex);
    free(v->rgba);
    free(v);
}

void video_update(Video *v) {
    double now = GetTime();
    double dt = fmin(now - v->last_t, 0.25);
    v->last_t = now;

    pthread_mutex_lock(&audio_lock);
    bool playing = v->playing;
    bool audible = audio_ok && audio_owner == v && vdec_has_audio(v->dec);
    pthread_mutex_unlock(&audio_lock);

    // The clock runs on wall time and follows the audio device, so a starved
    // audio buffer can never freeze video presentation.
    v->buffering = playing && !v->need_frame && vdec_starved(v->dec);
    if (playing && !v->need_frame && !v->buffering) {
        v->clock += dt * v->speed;
        double ac;
        if (audible && vdec_audio_clock(v->dec, &ac)) {
            double drift = ac - v->clock;
            if (fabs(drift) > 0.3) v->clock = ac;
            else v->clock += drift * 0.05;
        } else if (!audible && vdec_has_audio(v->dec)) {
            vdec_skip_audio(v->dec, v->clock);   // nobody plays it: don't let it fill up and stall decoding
        }
    }

    double pts;
    if (vdec_take_frame(v->dec, v->clock, v->need_frame, v->rgba, &pts)) {
        UpdateTexture(v->tex, v->rgba);
        v->has_frame = true;
        if (v->need_frame) {
            v->need_frame = false;
            if (pts > v->clock) v->clock = pts;
        }
    }
    if (playing && vdec_finished(v->dec)) {
        video_pause(v);
        if (v->duration > 0) v->clock = v->duration;
    }
}

Rectangle video_picture_rect(const Video *v, Rectangle area) {
    float vw = v->tex.width > 0 ? (float)v->tex.width : 16, vh = v->tex.height > 0 ? (float)v->tex.height : 9;
    float s = fminf(area.width / vw, area.height / vh);
    float w = vw * s, h = vh * s;
    return (Rectangle){ area.x + (area.width - w) / 2, area.y + (area.height - h) / 2, w, h };
}

void video_draw(Video *v, Rectangle area) {
    DrawRectangleRec(area, BLACK);
    if (!v->has_frame) return;
    Rectangle dst = video_picture_rect(v, area);
    DrawTexturePro(v->tex, (Rectangle){ 0, 0, (float)v->tex.width, (float)v->tex.height }, dst, (Vector2){ 0, 0 }, 0, WHITE);
}

/* ---- a part of the picture, enlarged: bicubic (Catmull-Rom) filtering, sharper than bilinear,
   in 9 bilinear taps (the texture is bilinear-filtered). Plain bilinear when the shader fails. */

static const char *BICUBIC_FS =
    "#version 330\n"
    "in vec2 fragTexCoord;\n"
    "in vec4 fragColor;\n"
    "uniform sampler2D texture0;\n"
    "uniform vec4 colDiffuse;\n"
    "uniform vec2 texSize;\n"
    "out vec4 finalColor;\n"
    "void main() {\n"
    "    vec2 p = fragTexCoord * texSize;\n"
    "    vec2 t1 = floor(p - 0.5) + 0.5;\n"
    "    vec2 f = p - t1;\n"
    "    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
    "    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
    "    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
    "    vec2 w3 = f * f * (-0.5 + 0.5 * f);\n"
    "    vec2 w12 = w1 + w2;\n"
    "    vec2 t0 = (t1 - 1.0) / texSize;\n"
    "    vec2 t3 = (t1 + 2.0) / texSize;\n"
    "    vec2 t12 = (t1 + w2 / w12) / texSize;\n"
    "    vec4 c = texture(texture0, vec2(t0.x, t0.y)) * w0.x * w0.y\n"
    "           + texture(texture0, vec2(t12.x, t0.y)) * w12.x * w0.y\n"
    "           + texture(texture0, vec2(t3.x, t0.y)) * w3.x * w0.y\n"
    "           + texture(texture0, vec2(t0.x, t12.y)) * w0.x * w12.y\n"
    "           + texture(texture0, vec2(t12.x, t12.y)) * w12.x * w12.y\n"
    "           + texture(texture0, vec2(t3.x, t12.y)) * w3.x * w12.y\n"
    "           + texture(texture0, vec2(t0.x, t3.y)) * w0.x * w3.y\n"
    "           + texture(texture0, vec2(t12.x, t3.y)) * w12.x * w3.y\n"
    "           + texture(texture0, vec2(t3.x, t3.y)) * w3.x * w3.y;\n"
    "    finalColor = vec4(c.rgb, 1.0) * colDiffuse * fragColor;\n"
    "}\n";

static Shader bicubic;
static int bicubic_size_loc = -1;
static int bicubic_state;   // 0 not tried, 1 ready, -1 unavailable

bool video_region_sharp(void) {
    if (bicubic_state == 0) {
        bicubic = LoadShaderFromMemory(NULL, BICUBIC_FS);
        bicubic_state = IsShaderValid(bicubic) && bicubic.id != rlGetShaderIdDefault() ? 1 : -1;
        if (bicubic_state == 1) bicubic_size_loc = GetShaderLocation(bicubic, "texSize");
    }
    return bicubic_state == 1;
}

Rectangle video_draw_region(Video *v, Rectangle region, Rectangle area) {
    DrawRectangleRec(area, BLACK);
    if (!v->has_frame || region.width <= 0 || region.height <= 0) return (Rectangle){ 0 };
    Rectangle src = { region.x * v->tex.width, region.y * v->tex.height, region.width * v->tex.width, region.height * v->tex.height };
    float s = fminf(area.width / src.width, area.height / src.height);
    Rectangle dst = { area.x + (area.width - src.width * s) / 2, area.y + (area.height - src.height * s) / 2, src.width * s, src.height * s };
    bool sharp = video_region_sharp();
    if (sharp) {
        float size[2] = { (float)v->tex.width, (float)v->tex.height };
        SetShaderValue(bicubic, bicubic_size_loc, size, SHADER_UNIFORM_VEC2);
        BeginShaderMode(bicubic);
    }
    DrawTexturePro(v->tex, src, dst, (Vector2){ 0, 0 }, 0, WHITE);
    if (sharp) EndShaderMode();
    return dst;
}

const char *video_path(const Video *v) { return v->path; }
const char *video_title(const Video *v) { return v->title; }
int video_width(const Video *v) { return v->tex.width; }
int video_height(const Video *v) { return v->tex.height; }
double video_time(const Video *v) { return v->clock; }
double video_duration(const Video *v) { return v->duration; }
bool video_seeking(const Video *v) { return v->need_frame; }
bool video_buffering(const Video *v) { return v->buffering; }
bool video_failed(const Video *v) { return vdec_failed(v->dec); }
bool video_has_audio(const Video *v) { return vdec_has_audio(v->dec); }

bool video_playing(const Video *v) {
    pthread_mutex_lock(&audio_lock);
    bool p = v->playing;
    pthread_mutex_unlock(&audio_lock);
    return p;
}

void video_play(Video *v) {
    if (v->duration > 0 && v->clock >= v->duration - 0.05) video_seek(v, 0);   // replay from the start
    pthread_mutex_lock(&audio_lock);
    if (audio_owner && audio_owner != v) audio_owner->playing = false;
    audio_owner = v;
    v->playing = true;
    pthread_mutex_unlock(&audio_lock);
    v->last_t = GetTime();
}

void video_pause(Video *v) {
    pthread_mutex_lock(&audio_lock);
    v->playing = false;
    pthread_mutex_unlock(&audio_lock);
}

void video_seek(Video *v, double t) {
    if (t < 0) t = 0;
    if (v->duration > 0 && t > v->duration) t = v->duration;
    vdec_seek(v->dec, t);
    v->clock = t;
    v->need_frame = true;
}

double video_speed(const Video *v) { return v->speed; }

void video_set_speed(Video *v, double speed) {
    v->speed = speed < 0.5 ? 0.5 : (speed > 4 ? 4 : speed);
    vdec_set_speed(v->dec, v->speed);
}

float video_volume(const Video *v) {
    pthread_mutex_lock(&audio_lock);
    float vol = v->volume;
    pthread_mutex_unlock(&audio_lock);
    return vol;
}

void video_set_volume(Video *v, float volume) {
    pthread_mutex_lock(&audio_lock);
    v->volume = volume < 0 ? 0 : (volume > 1 ? 1 : volume);
    pthread_mutex_unlock(&audio_lock);
}
