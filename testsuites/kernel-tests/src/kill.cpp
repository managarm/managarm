#include <atomic>
#include <cassert>
#include <utility>

#include <async/result.hpp>
#include <core/process-data.hpp>
#include <hel.h>
#include <hel-syscalls.h>
#include <helix/ipc.hpp>
#include <helix/timer.hpp>

#include "testsuite.hpp"

namespace {

// The threads of these tests have no TCB, so their entry points must not access thread-local storage.
[[gnu::no_stack_protector, noreturn]] void yieldForever() {
	while(true)
		helYield();
}

void *unservedWindow;
std::atomic<bool> aboutToFault;

// Blocks in a fault on unserved managed memory while the kernel writes to it.
[[gnu::no_stack_protector, noreturn]] void writeToUnservedMemory() {
	aboutToFault.store(true, std::memory_order_release);
	size_t actualSize;
	helGetRandomBytes(unservedWindow, 16, &actualSize);
	while(true)
		helYield();
}

// On x86_64, functions expect that their caller pushed a return address.
#if defined(__x86_64__)
constexpr size_t stackBias = 8;
#else
constexpr size_t stackBias = 0;
#endif

constexpr size_t stackSize = 0x4000;

// Killed threads terminate once their handle is closed, but each test still uses its own stack.
alignas(16) char runningStack[stackSize];
alignas(16) char faultingStack[stackSize];
alignas(16) char interruptedStack[stackSize];

helix::UniqueDescriptor createThread(void (*entry)(), char *stack) {
	HelHandle handle;
	HEL_CHECK(helCreateThread(core::getProcessHierarchy(), kHelNullHandle, kHelNullHandle,
			reinterpret_cast<void *>(entry), stack + stackSize - stackBias, 0, &handle));
	return helix::UniqueDescriptor{handle};
}

async::result<std::pair<HelError, uint64_t>> observeOnce(helix::BorrowedDescriptor thread) {
	helix::Observe observe;
	auto &&submit = helix::submitObserve(thread, &observe, helix::Dispatcher::global());
	co_await submit.async_wait();
	co_return {observe.error(), observe.observation()};
}

async::result<void> testKillRunningThread() {
	auto thread = createThread(&yieldForever, runningStack);

	HEL_CHECK(helKillThread(thread.getHandle()));
	auto [error, observation] = co_await observeOnce(thread);
	HEL_CHECK(error);
	assert(observation == kHelObserveKill);

	// The thread can be inspected but not resumed.
	HelThreadStats stats;
	HEL_CHECK(helQueryThreadStats(thread.getHandle(), &stats));
	assert(helResume(thread.getHandle()) == kHelErrIllegalState);
}

async::result<void> testKillCancelsFaultInSystemCall() {
	HelHandle backing, frontal;
	HEL_CHECK(helCreateManagedMemory(core::getProcessHierarchy(), kHelPageSize, 0,
			&backing, &frontal));
	HEL_CHECK(helMapMemory(frontal, kHelNullHandle, nullptr, 0, kHelPageSize,
			kHelMapProtRead | kHelMapProtWrite, &unservedWindow));

	auto thread = createThread(&writeToUnservedMemory, faultingStack);
	// Give the thread time to block in the fault. Nobody serves the backing side, so if kills
	// do not cancel the fault, the observation below never completes.
	while(!aboutToFault.load(std::memory_order_acquire))
		helYield();
	co_await helix::sleepFor(50'000'000);

	HEL_CHECK(helKillThread(thread.getHandle()));
	auto [error, observation] = co_await observeOnce(thread);
	HEL_CHECK(error);
	assert(observation == kHelObserveKill);

	thread = helix::UniqueDescriptor{};
	HEL_CHECK(helUnmapMemory(kHelNullHandle, unservedWindow, kHelPageSize));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, frontal));
	HEL_CHECK(helCloseDescriptor(kHelThisUniverse, backing));
}

async::result<void> testKillWhileInterrupted() {
	auto thread = createThread(&yieldForever, interruptedStack);

	HEL_CHECK(helInterruptThread(thread.getHandle()));
	{
		auto [error, observation] = co_await observeOnce(thread);
		HEL_CHECK(error);
		assert(observation == kHelObserveInterrupt);
	}

	// The kill only takes effect once the interrupt is handled.
	HEL_CHECK(helKillThread(thread.getHandle()));
	{
		auto [error, observation] = co_await observeOnce(thread);
		HEL_CHECK(error);
		assert(observation == kHelObserveInterrupt);
	}

	HEL_CHECK(helResume(thread.getHandle()));
	{
		auto [error, observation] = co_await observeOnce(thread);
		HEL_CHECK(error);
		assert(observation == kHelObserveKill);
	}
}

} // anonymous namespace

DEFINE_TEST(killRunningThread, ([] {
	async::run(testKillRunningThread(), helix::currentDispatcher);
}))

DEFINE_TEST(killCancelsFaultInSystemCall, ([] {
	async::run(testKillCancelsFaultInSystemCall(), helix::currentDispatcher);
}))

DEFINE_TEST(killWhileInterrupted, ([] {
	async::run(testKillWhileInterrupted(), helix::currentDispatcher);
}))
