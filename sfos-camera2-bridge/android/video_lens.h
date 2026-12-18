/**
 * @file video_lens.h
 * @brief Lens distortion correction of recorded video, on the GPU.
 *
 * Between the camera and the encoder's input surface: the camera renders
 * into an image reader of GPU-sampled buffers; a thread of our own draws
 * each frame, through the lens model's grid (src/lensdist.h, as the app's
 * viewfinder does), into the encoder's surface with the frame's own time
 * stamp. Everything it needs is checked when it is created: on any failure
 * the caller records uncorrected, as before.
 */

#ifndef SFOS_CAMERA2_VIDEO_LENS_H
#define SFOS_CAMERA2_VIDEO_LENS_H

#include <android/native_window.h>
#include <stdbool.h>

struct video_lens;

/* The lens profile as the app read it (the file's own frame, unbound):
 * ref_w, ref_h, fx, fy, cx, cy, then k1 k2 p1 p2 k3 k4 k5 k6. */
#define VIDEO_LENS_PARAMS 14

/* For frames of width x height into `output` (the encoder's persistent
 * input surface), the model bound to the active array (active_w x
 * active_h). NULL with *stage set when the platform cannot do it. */
struct video_lens *video_lens_create(ANativeWindow *output, int width, int height,
                                     const double params[VIDEO_LENS_PARAMS],
                                     int active_w, int active_h, const char **stage);

/* The window the camera renders into instead of the encoder's surface. */
ANativeWindow *video_lens_input(struct video_lens *lens);

/* The camera's zoom ratio (the frames are its centre 1/zoom); read for the
 * next frames. */
void video_lens_set_zoom(struct video_lens *lens, float zoom);

/* Frames drawn so far, and frames that could not be (for the log). */
void video_lens_counts(const struct video_lens *lens, long *drawn, long *failed);

/* After the camera stopped rendering into the input window. */
void video_lens_destroy(struct video_lens *lens);

#endif
