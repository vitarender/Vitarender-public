/* VitaRenderMedia: Hardware H.264 + AAC MP4 player (SceAvcdec + SceAudiodec). */
#ifndef VREN_VIDEO_H
#define VREN_VIDEO_H

#include <stdint.h>
#include <stdbool.h>
#include <vitarender.h>
#include <vren_gl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Optional callback to marshal GL calls (glGenTextures / glFinish) onto a dedicated GL thread */
typedef void (*VrenVideoGlExecFn)(void (*fn)(void *), void *arg);
void vrenVideoSetGlExecCallback(VrenVideoGlExecFn fn);

/* Start playing an MP4 file from Vita storage (stops any previous movie) */
bool vrenVideoPlay(const char *path, bool loop);
void vrenVideoStop(void);

/* Call once per frame: returns true once when a non-looping movie finishes */
bool     vrenVideoPoll(void);
bool     vrenVideoIsPlaying(void);
void     vrenVideoSetVolume(int vol);   /* 0..32768 (SCE_AUDIO_VOLUME_0DB) */
void     vrenVideoSetPause(bool pause);
uint32_t vrenVideoElapsedMs(void);
uint32_t vrenVideoFrameIndex(void);

/* Returns the VitaRender GL texture for the latest decoded picture (0 if none yet) */
GLuint   vrenVideoGetTexture(int *out_w, int *out_h, bool *out_fresh);

#ifdef __cplusplus
}
#endif

#endif /* VREN_VIDEO_H */
