// Linux stand-in for hle_movie_vt.h: the VideoToolbox lifecycle control (Stop/Flush cancelling a session wait)
// has no counterpart when decoders are synchronous libavcodec/dav1d calls on the submitter's thread entry, so
// cancel/continue are inert and wait always says "go".
#pragma once

typedef struct movie_vt_control { int cancelled; } movie_vt_control;
enum { MOVIE_VT_CANCELLED = 1 };
static inline void movie_vt_cancel(movie_vt_control *control) { if (control) control->cancelled = 1; }
static inline void movie_vt_continue(movie_vt_control *control) { if (control) control->cancelled = 0; }
static inline int movie_vt_wait(movie_vt_control *control) { return !(control && control->cancelled); }
static inline int movie_vt_wait_unavailable(movie_vt_control *control) { (void)control; return 1; }
