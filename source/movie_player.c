/* movie_player.c -- FMV cutscene playback (FFmpeg over the Fox GLES2 surface)
 *
 * Sonic's cutscenes are ordinary MPEG-4/AAC .mp4 files in assets/. The game
 * requests them from its update thread through AudioHelper, while EGL belongs
 * to the main thread. The request bridge below preserves Android's asynchronous
 * VideoSetDataSource/VideoIsPlaying behaviour and performs the blocking decode
 * on the render thread. Adapted from the CR3 Switch port.
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <switch.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

#include <EGL/egl.h>
#include <GLES2/gl2.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/channel_layout.h>

#include "movie_player.h"
#include "opensles.h"
#include "asset.h"
#include "util.h"

static void (*g_gl_invalidate)(void); // optional engine GL state-cache reset

static Mutex g_request_lock;
static int g_request_pending;
static int g_request_playing;
static char g_request_name[512];

void movie_set_gl_invalidate(void (*fn)(void)) { g_gl_invalidate = fn; }

void movie_init(void) {
  mutexInit(&g_request_lock);
  g_request_pending = 0;
  g_request_playing = 0;
  g_request_name[0] = 0;
}

int movie_request(const char *name) {
  if (!name || !name[0]) {
    debugPrintf("movie: rejected empty request\n");
    return 0;
  }

  mutexLock(&g_request_lock);
  if (g_request_playing) {
    debugPrintf("movie: request '%s' ignored while '%s' is active\n",
                name, g_request_name);
    mutexUnlock(&g_request_lock);
    return 0;
  }

  // Android's MovieHelper.setVideoSource appends .mp4 if the name contains no
  // dot. libfox passes "cutscene1", "cutscene9-1", etc.
  if (strchr(name, '.'))
    snprintf(g_request_name, sizeof(g_request_name), "%s", name);
  else
    snprintf(g_request_name, sizeof(g_request_name), "%s.mp4", name);

  g_request_pending = 1;
  g_request_playing = 1;
  debugPrintf("movie: queued %s\n", g_request_name);
  mutexUnlock(&g_request_lock);
  return 1;
}

int movie_is_playing(void) {
  int playing;
  mutexLock(&g_request_lock);
  playing = g_request_playing;
  mutexUnlock(&g_request_lock);
  return playing;
}

int movie_process_request(void) {
  char name[sizeof(g_request_name)];

  mutexLock(&g_request_lock);
  if (!g_request_pending) {
    mutexUnlock(&g_request_lock);
    return 0;
  }
  snprintf(name, sizeof(name), "%s", g_request_name);
  g_request_pending = 0;
  mutexUnlock(&g_request_lock);

  debugPrintf("movie: starting %s on render thread\n", name);
  int handled = movie_play(name);

  mutexLock(&g_request_lock);
  g_request_playing = 0;
  g_request_name[0] = 0;
  mutexUnlock(&g_request_lock);
  debugPrintf("movie: finished %s (handled=%d)\n", name, handled);
  return 1;
}

void movie_shutdown(void) {
  opensles_movie_end();
  mutexLock(&g_request_lock);
  g_request_pending = 0;
  g_request_playing = 0;
  g_request_name[0] = 0;
  mutexUnlock(&g_request_lock);
}

// Read the whole movie by asset name.
static uint8_t *read_movie(const char *name, int *out_size) {
  if (!name || !name[0])
    return NULL;

  void *a = AAssetManager_open_fake(NULL, name, 0);
  if (!a)
    return NULL;
  int64_t sz = AAsset_getLength64_fake(a);
  if (sz <= 32 || sz > 800LL * 1024 * 1024) { AAsset_close_fake(a); return NULL; }

  uint8_t *data = malloc((size_t)sz);
  if (!data) { AAsset_close_fake(a); return NULL; }

  int64_t got = 0;
  while (got < sz) {
    int n = AAsset_read_fake(a, data + got, (size_t)(sz - got));
    if (n <= 0) break;
    got += n;
  }
  AAsset_close_fake(a);
  if (got != sz) { free(data); return NULL; }

  *out_size = (int)sz;
  return data;
}

// --- in-memory AVIO ---------------------------------------------------------

typedef struct { const uint8_t *p; int size; int pos; } MemBuf;
static int mem_read(void *o, uint8_t *buf, int n) {
  MemBuf *m = o;
  int left = m->size - m->pos;
  if (left <= 0) return AVERROR_EOF;
  if (n > left) n = left;
  memcpy(buf, m->p + m->pos, n);
  m->pos += n;
  return n;
}
static int64_t mem_seek(void *o, int64_t off, int whence) {
  MemBuf *m = o;
  if (whence == AVSEEK_SIZE) return m->size;
  if (whence == SEEK_END) off += m->size;
  else if (whence == SEEK_CUR) off += m->pos;
  if (off < 0) off = 0;
  if (off > m->size) off = m->size;
  m->pos = (int)off;
  return m->pos;
}

// --- GLES2 fullscreen textured quad -----------------------------------------

static const char *VSH =
  "attribute vec2 aPos; attribute vec2 aTex; varying vec2 vTex;"
  "void main(){ vTex=aTex; gl_Position=vec4(aPos,0.0,1.0); }";
static const char *FSH =
  "precision mediump float; varying vec2 vTex; uniform sampler2D uTex;"
  "void main(){ gl_FragColor=texture2D(uTex,vTex); }";

static GLuint compile(GLenum type, const char *src) {
  GLuint s = glCreateShader(type);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { char log[256]; glGetShaderInfoLog(s, sizeof(log), NULL, log); debugPrintf("movie: shader err: %s\n", log); }
  return s;
}

typedef struct {
  GLuint prog, tex, vs, fs;
  GLint aPos, aTex, uTex;
  int sw, sh;
} GLVid;

static int gl_init(GLVid *g, int vw, int vh) {
  memset(g, 0, sizeof(*g));
  GLint vp[4] = { 0, 0, 0, 0 };
  glGetIntegerv(GL_VIEWPORT, vp); // the engine's current viewport == screen
  g->sw = vp[2] > 0 ? vp[2] : 1280;
  g->sh = vp[3] > 0 ? vp[3] : 720;
  g->vs = compile(GL_VERTEX_SHADER, VSH);
  g->fs = compile(GL_FRAGMENT_SHADER, FSH);
  g->prog = glCreateProgram();
  glAttachShader(g->prog, g->vs);
  glAttachShader(g->prog, g->fs);
  glLinkProgram(g->prog);
  GLint ok = 0; glGetProgramiv(g->prog, GL_LINK_STATUS, &ok);
  if (!ok) { debugPrintf("movie: program link failed\n"); return 0; }
  g->aPos = glGetAttribLocation(g->prog, "aPos");
  g->aTex = glGetAttribLocation(g->prog, "aTex");
  g->uTex = glGetUniformLocation(g->prog, "uTex");
  glGenTextures(1, &g->tex);
  glBindTexture(GL_TEXTURE_2D, g->tex);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  // Allocate texture storage once. Reallocating with glTexImage2D every frame
  // causes expensive Mesa/GPU synchronisation on Switch.
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, vw, vh, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, NULL);
  return 1;
}

static void gl_draw(GLVid *g, const uint8_t *rgba, int vw, int vh) {
  // letterbox: fit vw x vh inside the surface preserving aspect ratio
  float sa = (float)g->sw / (float)g->sh, va = (float)vw / (float)vh;
  float ex = 1.0f, ey = 1.0f;
  if (va > sa) ey = sa / va; else ex = va / sa;
  const GLfloat quad[] = {
    -ex,  ey, 0.0f, 0.0f,
    -ex, -ey, 0.0f, 1.0f,
     ex,  ey, 1.0f, 0.0f,
     ex, -ey, 1.0f, 1.0f,
  };
  glViewport(0, 0, g->sw, g->sh);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_BLEND);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glUseProgram(g->prog);
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, g->tex);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, vw, vh, GL_RGBA,
                  GL_UNSIGNED_BYTE, rgba);
  glUniform1i(g->uTex, 0);
  glEnableVertexAttribArray(g->aPos);
  glEnableVertexAttribArray(g->aTex);
  glVertexAttribPointer(g->aPos, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad);
  glVertexAttribPointer(g->aTex, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), quad + 2);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void gl_present(void) {
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface sfc = eglGetCurrentSurface(EGL_DRAW);
  if (dpy != EGL_NO_DISPLAY && sfc != EGL_NO_SURFACE)
    eglSwapBuffers(dpy, sfc);
}

static void gl_free(GLVid *g) {
  if (g->tex) glDeleteTextures(1, &g->tex);
  if (g->prog) glDeleteProgram(g->prog);
  if (g->vs) glDeleteShader(g->vs);
  if (g->fs) glDeleteShader(g->fs);
  glUseProgram(0);
}

// --- playback ---------------------------------------------------------------

static int skip_pressed(PadState *pad) {
  padUpdate(pad);
  return (padGetButtonsDown(pad) & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus)) != 0;
}

int movie_play(const char *name) {
  int msize = 0;
  uint8_t *mdata = read_movie(name, &msize);
  if (!mdata) {
    debugPrintf("movie: %s not found\n", name ? name : "(null)");
    return 0; // not found: just continue
  }
  cpu_boost(1); // H.264 software decode is heavy; boost for smooth playback

  int stop = 0;
  AVFormatContext *fmt = NULL;
  AVIOContext *avio = NULL;
  AVCodecContext *vdec = NULL, *adec = NULL;
  struct SwsContext *sws = NULL;
  SwrContext *swr = NULL;
  uint8_t *rgba = NULL;
  int16_t *apcm = NULL;
  AVPacket *pkt = NULL;
  AVFrame *frame = NULL;
  int vidx = -1, aidx = -1, vw = 0, vh = 0, dev_rate = 48000;
  int displayed_frames = 0;
  uint64_t playback_start = 0;
  GLVid gl; int gl_ok = 0;
  MemBuf mem = { mdata, msize, 0 };
  PadState pad;
  padInitializeDefault(&pad);

  unsigned char *iobuf = av_malloc(65536);
  avio = avio_alloc_context(iobuf, 65536, 0, &mem, mem_read, NULL, mem_seek);
  if (!avio) goto done;
  fmt = avformat_alloc_context();
  fmt->pb = avio;
  if (avformat_open_input(&fmt, NULL, NULL, NULL) < 0) { debugPrintf("movie: open_input failed\n"); goto done; }
  if (avformat_find_stream_info(fmt, NULL) < 0) { debugPrintf("movie: no stream info\n"); goto done; }

  for (unsigned i = 0; i < fmt->nb_streams; i++) {
    enum AVMediaType t = fmt->streams[i]->codecpar->codec_type;
    if (t == AVMEDIA_TYPE_VIDEO && vidx < 0) vidx = (int)i;
    else if (t == AVMEDIA_TYPE_AUDIO && aidx < 0) aidx = (int)i;
  }
  if (vidx < 0) goto done;

  {
    AVCodecParameters *vp = fmt->streams[vidx]->codecpar;
    const AVCodec *vc = avcodec_find_decoder(vp->codec_id);
    if (!vc) goto done;
    vdec = avcodec_alloc_context3(vc);
    avcodec_parameters_to_context(vdec, vp);
    vdec->thread_count = 3;
    if (avcodec_open2(vdec, vc, NULL) < 0) goto done;
    vw = vp->width; vh = vp->height;
    sws = sws_getContext(vw, vh, vdec->pix_fmt, vw, vh, AV_PIX_FMT_RGBA, SWS_BILINEAR, NULL, NULL, NULL);
    rgba = malloc((size_t)vw * vh * 4);
    if (!sws || !rgba) goto done;
  }

  // audio.c owns a fixed 44.1 kHz SDL device; resample the movie into it.
  dev_rate = opensles_movie_begin(44100);
  if (dev_rate <= 0) dev_rate = 44100;
  opensles_movie_set_paused(0); // play as soon as audio is queued

  if (aidx >= 0) {
    AVCodecParameters *ap = fmt->streams[aidx]->codecpar;
    const AVCodec *ac = avcodec_find_decoder(ap->codec_id);
    if (ac) {
      adec = avcodec_alloc_context3(ac);
      avcodec_parameters_to_context(adec, ap);
      if (avcodec_open2(adec, ac, NULL) == 0) {
        AVChannelLayout out_ch = AV_CHANNEL_LAYOUT_STEREO;
        if (swr_alloc_set_opts2(&swr, &out_ch, AV_SAMPLE_FMT_S16, dev_rate,
                                &adec->ch_layout, adec->sample_fmt, adec->sample_rate, 0, NULL) == 0 && swr)
          swr_init(swr);
        apcm = malloc((size_t)192000 * 2 * sizeof(int16_t));
      } else { aidx = -1; }
    } else { aidx = -1; }
  }

  gl_ok = gl_init(&gl, vw, vh);
  pkt = av_packet_alloc();
  frame = av_frame_alloc();

  const double tb_v = av_q2d(fmt->streams[vidx]->time_base);
  const double pts_origin = fmt->streams[vidx]->start_time != AV_NOPTS_VALUE
                              ? (double)fmt->streams[vidx]->start_time * tb_v : 0.0;
  const double declared_duration = fmt->streams[vidx]->duration != AV_NOPTS_VALUE
                                     ? (double)fmt->streams[vidx]->duration * tb_v
                                     : (fmt->duration > 0
                                          ? (double)fmt->duration / AV_TIME_BASE : 0.0);
  const double tickHz = (double)armGetSystemTickFreq();
  const uint64_t t0 = armGetSystemTick();
  playback_start = t0;

  while (!stop && av_read_frame(fmt, pkt) >= 0) {
    if (pkt->stream_index == aidx && adec && swr && apcm) {
      if (avcodec_send_packet(adec, pkt) == 0) {
        while (avcodec_receive_frame(adec, frame) == 0) {
          uint8_t *outp = (uint8_t *)apcm;
          int outn = swr_convert(swr, &outp, 192000,
                                 (const uint8_t **)frame->extended_data, frame->nb_samples);
          if (outn > 0) opensles_movie_queue(apcm, outn);
        }
      }
    } else if (pkt->stream_index == vidx) {
      if (avcodec_send_packet(vdec, pkt) == 0) {
        while (avcodec_receive_frame(vdec, frame) == 0) {
          double pts = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                         ? (double)frame->best_effort_timestamp * tb_v - pts_origin : 0.0;
          if (pts < 0.0) pts = 0.0;

          // These legacy MPEG-4 files contain packed frames beyond the MP4
          // track duration. Android stops at the declared duration; without
          // this guard FFmpeg exposes the cutscene a second time.
          if (declared_duration > 0.0 && pts + 0.0005 >= declared_duration) {
            debugPrintf("movie: reached declared duration %.3fs at pts %.3fs\n",
                        declared_duration, pts);
            stop = 1;
            break;
          }

          uint8_t *dst[4] = { rgba, NULL, NULL, NULL };
          int dstst[4] = { vw * 4, 0, 0, 0 };
          sws_scale(sws, (const uint8_t *const *)frame->data, frame->linesize, 0, vh, dst, dstst);

          // Use wall time as the master clock. Waiting on consumed audio
          // samples can deadlock when the current video packet precedes the
          // next audio packet: the audio clock stops and demux cannot advance.
          for (int spin = 0; spin < 2000 && !stop; spin++) {
            double clk = (double)(armGetSystemTick() - t0) / tickHz;
            if (clk + 0.001 >= pts) break;
            svcSleepThread(2000000ull); // 2ms
            if (skip_pressed(&pad)) stop = 1;
          }
          if (skip_pressed(&pad)) stop = 1;
          if (gl_ok) {
            gl_draw(&gl, rgba, vw, vh);
            gl_present();
            displayed_frames++;
          }
          if (stop) break;
        }
      }
    }
    av_packet_unref(pkt);
  }

done:
  if (gl_ok) gl_free(&gl);
  if (g_gl_invalidate) g_gl_invalidate(); // we changed GL state behind the engine's back
  uint64_t played_samples = opensles_movie_samples_played();
  opensles_movie_end();
  if (playback_start && displayed_frames > 0) {
    double elapsed = (double)(armGetSystemTick() - playback_start) /
                     (double)armGetSystemTickFreq();
    double audio_seconds = dev_rate > 0 ? (double)played_samples / dev_rate : 0.0;
    debugPrintf("movie: stats %s frames=%d elapsed=%.2fs avg=%.1f fps audio=%.2fs\n",
                name, displayed_frames, elapsed,
                elapsed > 0.0 ? (double)displayed_frames / elapsed : 0.0,
                audio_seconds);
  }
  if (pkt) av_packet_free(&pkt);
  if (frame) av_frame_free(&frame);
  if (swr) swr_free(&swr);
  if (sws) sws_freeContext(sws);
  if (vdec) avcodec_free_context(&vdec);
  if (adec) avcodec_free_context(&adec);
  if (fmt) avformat_close_input(&fmt);
  if (avio) { av_freep(&avio->buffer); avio_context_free(&avio); }
  free(rgba);
  free(apcm);
  free(mdata);
  cpu_boost(0);
  return 1;
}
