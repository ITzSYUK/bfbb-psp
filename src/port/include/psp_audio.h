#ifndef PSP_AUDIO_H
#define PSP_AUDIO_H
// Called only by iSnd on the main thread; the mixer owns its file descriptors.
bool psp_audio_init();
void psp_audio_exit();
bool psp_audio_play(int voice, const char* path, unsigned offset, unsigned size,
                    unsigned rate, bool loop, bool paused,
                    unsigned priority = 0, bool protected_voice = false);
void psp_audio_stop(int voice);
void psp_audio_pause(int voice, bool paused);
void psp_audio_params(int voice, float left, float right, float ratio);
bool psp_audio_active(int voice);
void psp_audio_suspend(bool paused);
void psp_audio_me_hold(bool hold);
void psp_audio_clear();
#endif
