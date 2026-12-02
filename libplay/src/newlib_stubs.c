/* SPDX-License-Identifier: MIT */
/* libplay: newlib_stubs -- SDRAM heap for malloc().
 * Rules: _sbrk hands out the _heap_start.._heap_end window of the linker
 *        script (only libplay/video.ld defines it); it never shrinks
 * Public API: _sbrk() (newlib hook)
 */
#include <stddef.h>

extern char _heap_start[];
extern char _heap_end[];

void *_sbrk(ptrdiff_t incr)
{
    static char *cur;

    if (cur == 0)
        cur = _heap_start;

    if (incr < 0)
        return (void *)-1;                 /* no shrink */

    if ((size_t)(_heap_end - cur) < (size_t)incr)
        return (void *)-1;                 /* out of heap */

    char *prev = cur;
    cur += incr;
    return prev;
}
