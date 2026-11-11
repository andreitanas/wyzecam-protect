#ifndef UVC_TALKBACK_H
#define UVC_TALKBACK_H

// Two-way audio: what a Protect user says into the app, played on the
// camera's speaker (docs/protect-streaming.md, Talkback). Protect and its
// clients send the audio as UDP datagrams to this port, with no message
// when a talk starts or ends: the listener is always there, and a talk is
// whatever arrives, until it has stopped arriving.
#define TALKBACK_PORT 7004

// Binds the port and starts the listener and the player. 0, or -1.
int talkback_start(void);
void talkback_stop(void);
// Protect's ChangeTalkbackSettings: Opus in RTP packets (1), or an ADTS AAC
// stream (0, the default)
void talkback_format(int opus);
// Protect's speaker switch and volume (0-100)
void talkback_volume(int enabled, int volume);

#endif
