// Standalone LifecycleFramePool unit test - zero Godot or FFmpeg dependencies.
// Build and run with tests/run_frame_pool_test.sh.

#include "../frame_pool.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {

int g_live_images = 0;

struct FakeImage {
	uint64_t id = 0;
	const uint8_t *source_ptr = nullptr;
	int size = 0;

	FakeImage(uint64_t p_id, const uint8_t *p_ptr, int p_size) :
			id(p_id), source_ptr(p_ptr), size(p_size) {
		g_live_images++;
	}

	~FakeImage() {
		g_live_images--;
	}
};

using FakeHandle = std::shared_ptr<FakeImage>;

struct FakeBuffer {
	std::vector<uint8_t> data;
	int resize_calls = 0;
	int clear_calls = 0;
};

struct FakeTraits {
	static bool is_uniquely_owned(const FakeHandle &p_handle) {
		return !p_handle || p_handle.use_count() <= 1;
	}

	static void reset_handle(FakeHandle &p_handle) {
		p_handle.reset();
	}

	static void resize_buffer(FakeBuffer &p_buffer, int p_size) {
		if (static_cast<int>(p_buffer.data.size()) != p_size) {
			p_buffer.data.resize(static_cast<size_t>(p_size));
			p_buffer.resize_calls++;
		}
	}

	static void clear_buffer(FakeBuffer &p_buffer) {
		p_buffer.data.clear();
		p_buffer.data.shrink_to_fit();
		p_buffer.clear_calls++;
	}
};

using TestPool = LifecycleFramePool<FakeBuffer, FakeHandle, FakeTraits, 8>;

#define CHECK(cond)                                                               \
	do {                                                                          \
		if (!(cond)) {                                                            \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return false;                                                         \
		}                                                                         \
	} while (0)

FakeHandle make_and_retain(TestPool &p_pool, int p_size, uint64_t p_id, uint8_t p_fill, FakeBuffer **r_buf = nullptr) {
	FakeBuffer &buf = p_pool.acquire(p_size);
	if (r_buf != nullptr) {
		*r_buf = &buf;
	}
	if (p_size > 0) {
		std::memset(buf.data.data(), p_fill, static_cast<size_t>(p_size));
	}
	FakeHandle handle = std::make_shared<FakeImage>(p_id, buf.data.data(), p_size);
	p_pool.retain(handle);
	return handle;
}

bool test_inplace_reuse_when_refcount_returns_to_one() {
	g_live_images = 0;
	TestPool pool;

	FakeBuffer *slot0 = nullptr;
	const uint8_t *slot0_ptr = nullptr;
	{
		FakeHandle h0 = make_and_retain(pool, 256, 1, 0x11, &slot0);
		slot0_ptr = slot0->data.data();
		CHECK(h0.use_count() == 2);
		CHECK(g_live_images == 1);
		CHECK(slot0->resize_calls == 1);
	}
	// External reference dropped; pool still holds refcount == 1 until slot0 is recycled.
	CHECK(g_live_images == 1);

	// Fill remaining 7 slots, releasing each external handle immediately.
	for (int i = 1; i < 8; i++) {
		FakeHandle hi = make_and_retain(pool, 256, static_cast<uint64_t>(i + 1), static_cast<uint8_t>(0x20 + i));
		CHECK(hi.use_count() == 2);
	}
	CHECK(g_live_images == 8);

	// Next acquire wraps around to slot 0, drops slot 0's previous handle, and reuses in place.
	FakeBuffer *reused = nullptr;
	FakeHandle h8 = make_and_retain(pool, 256, 9, 0x99, &reused);
	CHECK(reused == slot0);
	CHECK(reused->data.data() == slot0_ptr);
	CHECK(reused->resize_calls == 1);
	CHECK(g_live_images == 8);
	CHECK(h8.use_count() == 2);

	pool.clear();
	h8.reset();
	CHECK(g_live_images == 0);
	return true;
}

bool test_skips_externally_held_slots() {
	g_live_images = 0;
	TestPool pool;

	FakeBuffer *slot0 = nullptr;
	FakeBuffer *slot1 = nullptr;
	FakeHandle held0 = make_and_retain(pool, 128, 100, 0xAA, &slot0);
	{
		FakeHandle temp1 = make_and_retain(pool, 128, 101, 0xBB, &slot1);
		CHECK(slot1 != slot0);
		CHECK(temp1.use_count() == 2);
	}
	// Fill slots 2..7 and drop external handles.
	for (int i = 2; i < 8; i++) {
		make_and_retain(pool, 128, static_cast<uint64_t>(100 + i), static_cast<uint8_t>(i));
	}
	CHECK(held0.use_count() == 2);

	// next now points to slot 0, which has refcount == 2 -> must skip slot 0 and pick slot 1.
	FakeBuffer *picked = nullptr;
	FakeHandle next_h = make_and_retain(pool, 128, 200, 0xCC, &picked);
	CHECK(picked == slot1);
	CHECK(picked != slot0);
	CHECK(slot0->data[0] == 0xAA);
	CHECK(held0.use_count() == 2);

	held0.reset();
	next_h.reset();
	pool.clear();
	CHECK(g_live_images == 0);
	return true;
}

bool test_overflow_fallback_and_recovery() {
	g_live_images = 0;
	TestPool pool;

	FakeBuffer *slots[8] = {};
	FakeHandle held[8];
	for (int i = 0; i < 8; i++) {
		held[i] = make_and_retain(pool, 64, static_cast<uint64_t>(i + 1), static_cast<uint8_t>(0x30 + i), &slots[i]);
		CHECK(held[i].use_count() == 2);
	}
	CHECK(g_live_images == 8);

	// All 8 slots are held (refcount == 2): acquire must fall back to overflow.
	FakeBuffer *overflow1 = nullptr;
	FakeHandle h_ov1 = make_and_retain(pool, 64, 90, 0xEE, &overflow1);
	for (int i = 0; i < 8; i++) {
		CHECK(overflow1 != slots[i]);
		// retain() must have been ignored (last_acquired == -1), so handle is only held by h_ov1.
		CHECK(held[i].use_count() == 2);
		CHECK(slots[i]->data[0] == static_cast<uint8_t>(0x30 + i));
	}
	CHECK(h_ov1.use_count() == 1);
	CHECK(g_live_images == 9);

	// A second acquire while all 8 slots remain held also uses overflow.
	FakeBuffer *overflow2 = nullptr;
	FakeHandle h_ov2 = make_and_retain(pool, 64, 91, 0xFF, &overflow2);
	CHECK(overflow2 == overflow1);
	CHECK(h_ov2.use_count() == 1);
	CHECK(g_live_images == 10);

	// Release slot 3; next acquire must recover from overflow and reuse slot 3.
	held[3].reset();
	FakeBuffer *recovered = nullptr;
	FakeHandle h_rec = make_and_retain(pool, 64, 92, 0x55, &recovered);
	CHECK(recovered == slots[3]);
	CHECK(h_rec.use_count() == 2);

	for (int i = 0; i < 8; i++) {
		held[i].reset();
	}
	h_ov1.reset();
	h_ov2.reset();
	h_rec.reset();
	pool.clear();
	CHECK(g_live_images == 0);
	return true;
}

bool test_resize_on_geometry_change() {
	g_live_images = 0;
	TestPool pool;

	// Use all 8 slots at 100 bytes.
	FakeBuffer *slots[8] = {};
	for (int i = 0; i < 8; i++) {
		make_and_retain(pool, 100, static_cast<uint64_t>(i + 1), 0x01, &slots[i]);
		CHECK(static_cast<int>(slots[i]->data.size()) == 100);
		CHECK(slots[i]->resize_calls == 1);
	}

	// Same geometry -> no resize.
	FakeBuffer *same = &pool.acquire(100);
	CHECK(same == slots[0]);
	CHECK(same->resize_calls == 1);
	pool.retain(std::make_shared<FakeImage>(10, same->data.data(), 100));

	// Grow geometry on slot 1 -> resizes to 400.
	FakeBuffer *grown = &pool.acquire(400);
	CHECK(grown == slots[1]);
	CHECK(static_cast<int>(grown->data.size()) == 400);
	CHECK(grown->resize_calls == 2);
	pool.retain(std::make_shared<FakeImage>(11, grown->data.data(), 400));

	// Shrink geometry on slot 2 -> resizes to 32.
	FakeBuffer *shrunk = &pool.acquire(32);
	CHECK(shrunk == slots[2]);
	CHECK(static_cast<int>(shrunk->data.size()) == 32);
	CHECK(shrunk->resize_calls == 2);
	pool.retain(std::make_shared<FakeImage>(12, shrunk->data.data(), 32));

	// Verify overflow also resizes on geometry change.
	FakeHandle held[8];
	for (int i = 0; i < 8; i++) {
		held[i] = make_and_retain(pool, 32, static_cast<uint64_t>(20 + i), 0x02);
	}
	FakeBuffer &ov_small = pool.acquire(48);
	CHECK(static_cast<int>(ov_small.data.size()) == 48);
	CHECK(ov_small.resize_calls == 1);

	FakeBuffer &ov_same = pool.acquire(48);
	CHECK(&ov_same == &ov_small);
	CHECK(ov_same.resize_calls == 1);

	FakeBuffer &ov_large = pool.acquire(512);
	CHECK(&ov_large == &ov_small);
	CHECK(static_cast<int>(ov_large.data.size()) == 512);
	CHECK(ov_large.resize_calls == 2);

	for (int i = 0; i < 8; i++) {
		held[i].reset();
	}
	pool.clear();
	CHECK(g_live_images == 0);
	return true;
}

bool test_clear_releases_handles_buffers_and_overflow() {
	g_live_images = 0;
	TestPool pool;

	FakeBuffer *slots[8] = {};
	FakeHandle held[8];
	for (int i = 0; i < 8; i++) {
		held[i] = make_and_retain(pool, 128, static_cast<uint64_t>(i + 1), 0x77, &slots[i]);
	}
	FakeBuffer &ov = pool.acquire(256);
	for (int i = 0; i < 8; i++) {
		CHECK(&ov != slots[i]);
	}
	CHECK(static_cast<int>(ov.data.size()) == 256);

	// Drop external handles so only the pool retains the 8 handles; also advance next to 3
	// via another partial cycle before testing clear().
	for (int i = 0; i < 8; i++) {
		held[i].reset();
	}
	for (int i = 0; i < 3; i++) {
		make_and_retain(pool, 128, static_cast<uint64_t>(50 + i), 0x88);
	}
	CHECK(g_live_images == 8);

	pool.clear();

	CHECK(g_live_images == 0);
	for (int i = 0; i < 8; i++) {
		CHECK(slots[i]->data.empty());
		CHECK(slots[i]->clear_calls == 1);
	}
	CHECK(ov.data.empty());
	CHECK(ov.clear_calls == 1);

	// last_acquired must have been reset to -1 so retain() without acquire() is a no-op.
	{
		FakeHandle stray = std::make_shared<FakeImage>(999, nullptr, 0);
		pool.retain(stray);
		CHECK(stray.use_count() == 1);
	}
	CHECK(g_live_images == 0);

	// next must have been reset to 0 so the next acquire() returns slot 0.
	FakeBuffer *first_after_clear = &pool.acquire(64);
	CHECK(first_after_clear == slots[0]);

	pool.clear();
	CHECK(g_live_images == 0);
	return true;
}

} // namespace

int main() {
	struct TestCase {
		const char *name;
		bool (*fn)();
	};
	const TestCase cases[] = {
		{ "inplace_reuse_when_refcount_returns_to_one", test_inplace_reuse_when_refcount_returns_to_one },
		{ "skips_externally_held_slots", test_skips_externally_held_slots },
		{ "overflow_fallback_and_recovery", test_overflow_fallback_and_recovery },
		{ "resize_on_geometry_change", test_resize_on_geometry_change },
		{ "clear_releases_handles_buffers_and_overflow", test_clear_releases_handles_buffers_and_overflow },
	};

	int failed = 0;
	for (const TestCase &tc : cases) {
		if (tc.fn()) {
			std::printf("PASS %s\n", tc.name);
		} else {
			std::printf("FAIL %s\n", tc.name);
			failed++;
		}
	}
	return failed == 0 ? 0 : 1;
}
