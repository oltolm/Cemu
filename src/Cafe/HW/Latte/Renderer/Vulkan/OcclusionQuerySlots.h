#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// The slots of the occlusion query pool. A query takes one when it begins and one more each time a command buffer begins
// while it is active; it gives them back once the command buffers it was recorded in have finished and its result has been
// collected. A game can begin hundreds of queries with barely any drawing in between (Devil's Third does), all recorded
// into the one command buffer, so the pool can run out without the GPU ever falling behind.
class OcclusionQuerySlots
{
public:
	explicit OcclusionQuerySlots(uint32_t count)
	{
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++)
			m_free.emplace_back((uint16_t)i);
	}

	size_t Available() const { return m_free.size(); }

	// the caller makes sure one is available (see EnsureAvailable)
	uint32_t Acquire()
	{
		const uint32_t index = m_free.back();
		m_free.pop_back();
		return index;
	}

	void Release(uint32_t index) { m_free.emplace_back((uint16_t)index); }

	// Called before a query begins, when no query is active: if fewer than `reserve` slots are free, reclaim() takes back
	// those of queries whose command buffers have finished; if that is not enough, finishAll() submits the command buffer
	// being recorded and waits for the GPU, after which reclaim() takes back all of them. Returns whether it had to wait.
	template<typename TReclaim, typename TFinishAll>
	bool EnsureAvailable(size_t reserve, TReclaim&& reclaim, TFinishAll&& finishAll)
	{
		if (m_free.size() >= reserve)
			return false;
		reclaim();
		if (m_free.size() >= reserve)
			return false;
		finishAll();
		reclaim();
		return true;
	}

private:
	std::vector<uint16_t> m_free;
};
