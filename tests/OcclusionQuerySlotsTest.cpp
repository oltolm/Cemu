// Unit test for the occlusion query slot pool (Vulkan renderer): a burst of queries recorded into one command buffer must
// not exhaust the pool ("Vulkan-Error: Exhausted query pool", followed by a debug break that ends the process).
// The GPU is simulated: a slot is freed once the command buffer its query was recorded in has finished and the slot has
// been reclaimed, as LatteQueryObjectVk::handleFinishedFragments does.

#include "Cafe/HW/Latte/Renderer/Vulkan/OcclusionQuerySlots.h"

#include <algorithm>
#include <cstdio>
#include <vector>

static int s_failures = 0;

#define CHECK(cond) \
	do { if (!(cond)) { std::printf("%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); s_failures++; } } while (0)

constexpr uint32_t POOL_SIZE = 1024;      // VulkanRenderer::OCCLUSION_QUERY_POOL_SIZE
constexpr size_t RESERVED_SLOTS = 64;     // VulkanRenderer::occlusionQuery_create

struct SimulatedRenderer
{
	OcclusionQuerySlots slots{ POOL_SIZE };
	uint64_t recording = 0;   // the command buffer being recorded (= the number submitted so far)
	uint64_t finished = 0;    // command buffers below this have finished on the GPU
	uint64_t gpuLag;          // how many submitted command buffers the GPU is behind
	struct Held
	{
		uint32_t slot;
		uint64_t commandBuffer;
	};
	std::vector<Held> held;   // slots of queries not taken back yet
	int waits = 0;            // times the renderer had to wait for the GPU

	explicit SimulatedRenderer(uint64_t lag) : gpuLag(lag) {}

	void Submit()
	{
		recording++;
		if (recording > gpuLag)
			finished = std::max(finished, recording - gpuLag);
	}

	// ProcessFinishedCommandBuffers + handleFinishedFragments of every query
	void Reclaim()
	{
		std::erase_if(held, [&](const Held& h) {
			if (h.commandBuffer >= finished)
				return false;
			slots.Release(h.slot);
			return true;
		});
	}

	// WaitCommandBufferFinished(GetCurrentCommandBufferId()): submits the command buffer being recorded, waits for all
	void FinishAll()
	{
		Submit();
		finished = recording;
		waits++;
	}

	// occlusionQuery_create + begin; false where the renderer would hit "Exhausted query pool"
	bool BeginQuery(bool ensureAvailable)
	{
		if (ensureAvailable)
			slots.EnsureAvailable(RESERVED_SLOTS, [this] { Reclaim(); }, [this] { FinishAll(); });
		if (slots.Available() == 0)
			return false;
		held.push_back({ slots.Acquire(), recording });
		return true;
	}
};

// Before the fix: queries were only collected by LatteQuery_UpdateFinishedQueries (every 8th query begin), which can
// free nothing while all of them sit in the command buffer being recorded. A burst bigger than the pool runs out.
static void BurstWithoutEnsureAvailableExhaustsThePool()
{
	SimulatedRenderer r(2);
	int begun = 0;
	for (int i = 0; i < 2000; i++)
	{
		if (i % 8 == 0)
			r.Reclaim();
		if (!r.BeginQuery(false))
			break;
		begun++;
	}
	CHECK(begun == (int)POOL_SIZE);
}

// The fix: when slots run low, the command buffer is submitted and the slots taken back.
static void BurstWithEnsureAvailableNeverRunsOut()
{
	SimulatedRenderer r(2);
	int begun = 0;
	for (int i = 0; i < 2000; i++)
		begun += r.BeginQuery(true) ? 1 : 0;
	CHECK(begun == 2000);
	// one wait per (POOL_SIZE - RESERVED_SLOTS) queries of the burst, no more
	CHECK(r.waits == 2);
}

// Normal play: tens of queries a frame, the command buffer submitted every few queries, the GPU a few command buffers
// behind. Slots are taken back as command buffers finish; the renderer never has to wait.
static void SteadyStateNeverWaits()
{
	SimulatedRenderer r(3);
	int failed = 0;
	for (int frame = 0; frame < 1000; frame++)
		for (int q = 0; q < 50; q++)
		{
			failed += r.BeginQuery(true) ? 0 : 1;
			if (q % 10 == 9)
				r.Submit(); // (RequestSubmitSoon after a query ends)
		}
	CHECK(failed == 0);
	CHECK(r.waits == 0);
}

int main()
{
	BurstWithoutEnsureAvailableExhaustsThePool();
	BurstWithEnsureAvailableNeverRunsOut();
	SteadyStateNeverWaits();
	if (s_failures)
	{
		std::printf("%d check(s) failed\n", s_failures);
		return 1;
	}
	std::printf("all checks passed\n");
	return 0;
}
