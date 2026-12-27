#ifndef _AUDIO_H_
#define _AUDIO_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Music and sounds, through SDL_mixer : WAV, AIFF, MP3, FLAC and Ogg Vorbis.

typedef struct AudioClip AudioClip;   // a loaded sound
typedef struct AudioVoice AudioVoice; // a sound being played

typedef enum
{
    AUDIO_BUS_MUSIC,
    AUDIO_BUS_SOUND,
    AUDIO_BUS_COUNT
} AudioBus;

int audio_init(void);  // 0 if no audio device could be opened ; every other call is then a no-op
void audio_shutdown(void);

void audio_set_volumes(float master, float music, float sound);

// `path` is absolute. `stream` : decoded while playing rather than up front, for long music.
AudioClip* audio_load(const char* path, int stream);

// From memory, not copied : `data` is SDL_free()d with the clip, even on failure. The contents of a sound file, decoded
// while playing ; or samples, already decoded : interleaved 16-bit ones, nothing left to do but mix them.
AudioClip* audio_load_memory(void* data, size_t size);
AudioClip* audio_create_pcm16(void* samples, size_t size, int rate, int channels);

void audio_destroy_clip(AudioClip* clip);
float audio_clip_duration(AudioClip* clip); // seconds

AudioVoice* audio_play(AudioClip* clip, AudioBus bus, float volume, int loop);
void audio_set_voice_position(AudioVoice* voice, float x, float y, float z); // relative to the listener, for 3D sound
void audio_stop(AudioVoice* voice);   // and releases it
void audio_stop_all(void);            // releases every voice
int audio_is_playing(AudioVoice* voice);

#ifdef __cplusplus
}
#endif

#endif // _AUDIO_H_
