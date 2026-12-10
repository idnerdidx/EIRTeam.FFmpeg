/**************************************************************************/
/*  frame_pool.h                                                          */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             EIRTeam.FFmpeg                             */
/*                         https://ph.eirteam.moe                         */
/**************************************************************************/
/* Copyright (c) 2023-present Álex Román (EIRTeam) & contributors.        */
/*                                                                        */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

#ifndef FRAME_POOL_H
#define FRAME_POOL_H

// Deliberately free of Godot types so tests/frame_pool_test.cpp can build it standalone.

// A pool of reusable pixel buffers, recycled by ACTUAL LIFETIME rather than by position.
//
// Callers build a copy-on-write handle (such as Godot's Image::create_from_data over a
// PackedByteArray) from the returned buffer. A buffer whose handle still has an external
// reference cannot be written again without copy-on-write detaching and allocating.
//
// acquire() scans Slots from `next`, skipping any slot whose handle is still externally
// referenced, drops the pool's own handle reference so the buffer is uniquely owned, and
// resizes only if needed. If all slots are still in flight, it falls back to a separate
// overflow buffer with last_acquired = -1 so live consumer handles are never overwritten.
// clear() drops all retained handles and clears all buffers, allowing deterministic teardown
// on the owning decoder before the worker thread exits.
template <typename Buffer, typename Handle, typename Traits, int Slots = 8>
class LifecycleFramePool {
	static_assert(Slots > 0, "LifecycleFramePool requires at least one slot");

	Buffer bufs[Slots];
	Handle held[Slots];
	Buffer overflow;
	int next = 0;
	int last_acquired = -1;

public:
	LifecycleFramePool() = default;
	LifecycleFramePool(const LifecycleFramePool &) = delete;
	LifecycleFramePool &operator=(const LifecycleFramePool &) = delete;
	~LifecycleFramePool() = default;

	Buffer &acquire(int p_size) {
		for (int i = 0; i < Slots; i++) {
			const int slot = (next + i) % Slots;
			// held[] is the pool's own reference; !is_uniquely_owned means a consumer still holds it.
			if (!Traits::is_uniquely_owned(held[slot])) {
				continue;
			}
			Traits::reset_handle(held[slot]); // Drop ours; the buffer is now uniquely the pool's.
			next = (slot + 1) % Slots;
			last_acquired = slot;
			Traits::resize_buffer(bufs[slot], p_size);
			return bufs[slot];
		}
		last_acquired = -1;
		// Every slot still in flight. The overflow buffer is shared, so handing it out twice
		// is safe only when the caller's handle uses copy-on-write on the next write.
		Traits::resize_buffer(overflow, p_size);
		return overflow;
	}

	// Record the handle built from the last acquire(), so that slot can be recycled once the
	// consumer lets go of it.
	void retain(const Handle &p_handle) {
		if (last_acquired >= 0) {
			held[last_acquired] = p_handle;
		}
	}

	// Release all retained handles and clear all pooled buffers (including overflow).
	void clear() {
		for (int i = 0; i < Slots; i++) {
			Traits::reset_handle(held[i]);
			Traits::clear_buffer(bufs[i]);
		}
		Traits::clear_buffer(overflow);
		next = 0;
		last_acquired = -1;
	}
};

#endif // FRAME_POOL_H
