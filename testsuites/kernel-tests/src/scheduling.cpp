#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#include <hel.h>
#include <hel-syscalls.h>
#include <helix/clock.hpp>

#include "testsuite.hpp"

namespace {

void moveToCpu(int cpu, size_t maskSize) {
	std::vector<uint8_t> mask(maskSize);
	mask[cpu / 8] = 1 << (cpu % 8);
	HEL_CHECK(helSetAffinity(kHelThisThread, mask.data(), mask.size()));

	while(true) {
		int current;
		HEL_CHECK(helGetCurrentCpu(&current));
		if(current == cpu)
			break;
		HEL_CHECK(helYield());
	}
}

} // anonymous namespace

// A thread still gets CPU time while a thread of higher priority monopolizes its CPU.
DEFINE_TEST(lowPriorityThreadIsNotStarved, ([] {
	uint8_t savedMask[128];
	size_t maskSize;
	HEL_CHECK(helGetAffinity(kHelThisThread, savedMask, sizeof(savedMask), &maskSize));

	int cpu;
	HEL_CHECK(helGetCurrentCpu(&cpu));
	moveToCpu(cpu, maskSize);

	std::atomic<bool> spinning{false};
	std::atomic<bool> done{false};
	std::thread hog{[&] {
		moveToCpu(cpu, maskSize);
		HEL_CHECK(helSetPriority(kHelThisThread, 1));

		auto start = helix::getClock();
		spinning.store(true);
		while(helix::getClock() - start < 1'000'000'000)
			;
		done.store(true);
	}};

	// Both threads share a CPU, so a gap between two samples means that the hog ran in between.
	int slices = 0;
	uint64_t last = 0;
	while(!done.load()) {
		if(!spinning.load())
			continue;
		auto now = helix::getClock();
		if(now - last > 10'000'000)
			++slices;
		last = now;
	}
	hog.join();

	HEL_CHECK(helSetAffinity(kHelThisThread, savedMask, maskSize));

	// On a kernel that starves this thread, it does not see the hog spin at all.
	assert(slices >= 2);
}))
