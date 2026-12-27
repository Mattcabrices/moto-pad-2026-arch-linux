/* SPDX-License-Identifier: GPL-2.0 */
/* The made-up bitstream of pad_vdec_fake.c and v4l2-test.c. One fake_au is one access unit, at the start of its buffer. */
#ifndef FAKE_STREAM_H
#define FAKE_STREAM_H
#include <linux/types.h>
#define FAKE_MAGIC	0x56444150
#define FAKE_REORDER	2
#define FAKE_FRAMES	6	/* buffers a stream needs */
#define FAKE_KEY		1	/* starts over; may bring a new size */
#define FAKE_B			2	/* not a reference */
#define FAKE_NO_OUTPUT		4	/* decoded, never shown */
#define FAKE_BROKEN		8	/* refused */
#define FAKE_UNSUPPORTED	16
#define FAKE_DIE		32	/* the firmware never answers again */
#define FAKE_MORE		64	/* needs one frame more first */
#define FAKE_KEEP		128	/* the frame is kept, and never shown */
struct fake_au { __u32 magic, w, h, id, flags; };	/* id: place in display order */
#endif
