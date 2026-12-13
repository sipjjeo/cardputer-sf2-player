#pragma once

/* Serial console over USB-Serial/JTAG so playback can be driven (and verified)
 * without touching the keyboard:
 *   l            list tracks
 *   p <index>    play track by index
 *   n / b        next / previous track
 *   t            pause / resume
 *   s            stop
 *   d            drum smoke test (channel 9)
 *   c            chord smoke test (channel 0, C major)
 *   i            runtime info
 *   + / -        volume up / down
 */
void cmd_start(void);
