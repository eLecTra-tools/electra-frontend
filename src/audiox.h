// audiox.h - The sound of a video, read from a file or a network stream, written as the WAV that
// whisper reads (16 kHz, mono, 16-bit). Runs on its own thread; video packets are skipped
// without being decoded. Over the network the whole file still arrives (sound and pictures are
// interleaved), but nothing except the sound is kept.
#ifndef ELECTRA_AUDIOX_H
#define ELECTRA_AUDIOX_H

typedef struct AudioJob AudioJob;

AudioJob *audiox_start(const char *src, const char *wav);   // NULL when the thread cannot start
// 0 while working (*progress 0..1, -1 while unknown), 1 done (the WAV is in place), -1 failed (err)
int audiox_poll(AudioJob *j, double *progress, char *err, int errlen);
void audiox_free(AudioJob *j);   // stops a running job (its partial file is removed)

#endif
