/* movie_player.h -- FMV cutscene playback for the Sonic 4 Episode II port
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#ifndef __MOVIE_PLAYER_H__
#define __MOVIE_PLAYER_H__

// Initialise the request bridge before the game update thread starts.
void movie_init(void);

// Queue a cutscene from the game/JNI thread. Sonic passes names such as
// "cutscene1"; the Android MovieHelper appends .mp4 when there is no extension,
// so the shim mirrors that behaviour. Returns non-zero when accepted.
int movie_request(const char *name);

// Called on the main/render thread. If a request is pending, plays it to
// completion (or until skipped) and returns non-zero.
int movie_process_request(void);

// Mirrors AudioHelper.VideoIsPlaying(): true from the moment a request is
// accepted until playback has completed or failed.
int movie_is_playing(void);

// Play the named MP4 directly. Must be called on the EGL render thread.
// Returns non-zero when the file was found/handled. A/B/+ skips playback.
int movie_play(const char *name);

// Optional engine GL state-cache reset hook.
void movie_set_gl_invalidate(void (*fn)(void));

void movie_shutdown(void);

#endif
