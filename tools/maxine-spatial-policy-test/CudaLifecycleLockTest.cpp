#include <atomic>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <vector>

#include "../../Source/CudaLifecycleLock.h"

using namespace std::chrono_literals;

namespace {

void Check(bool condition, const char* what)
{
	if (condition) return;
	std::cerr << "FAILED: " << what << std::endl;
	std::_Exit(1);
}

auto& Lock() { return SharedCudaLifecycleMutex(); }

template <class F>
auto OnThread(F&& f) { return std::async(std::launch::async, std::forward<F>(f)); }

bool FrameCanStart()
{
	return OnThread([] { return std::shared_lock(Lock(), std::try_to_lock).owns_lock(); }).get();
}

bool TransitionCanStart()
{
	return OnThread([] { return std::unique_lock(Lock(), std::try_to_lock).owns_lock(); }).get();
}

void FramesShareAndTransitionsExclude()
{
	{
		std::shared_lock frame(Lock(), std::try_to_lock);
		Check(frame.owns_lock(), "a frame starts when nothing else runs");
		Check(FrameCanStart(), "Maxine upscaling and frame generation may overlap");
		Check(!TransitionCanStart(), "a transition must not overlap a frame");
	}
	{
		std::lock_guard transition(Lock());
		Check(!FrameCanStart(), "a frame must be skipped during a transition");
		Check(!TransitionCanStart(), "transitions must not overlap each other");
	}
	Check(FrameCanStart() && TransitionCanStart(), "everything is released afterwards");
}

void WaitingTransitionIsNotStarved()
{
	std::shared_lock frame(Lock(), std::try_to_lock);
	auto transition = OnThread([] { std::lock_guard lock(Lock()); });
	// New frames are refused as soon as the transition is queued.
	while (FrameCanStart()) std::this_thread::yield();
	Check(transition.wait_for(20ms) == std::future_status::timeout, "a transition waits for the running frame");
	frame.unlock();
	Check(transition.wait_for(5s) == std::future_status::ready, "a transition runs once the frame ends");
	transition.get();
}

void FrameCanResetItsEffect()
{
	std::shared_lock frame(Lock(), std::try_to_lock);
	{
		std::lock_guard reset(Lock());
		std::lock_guard nested(Lock());
		Check(!FrameCanStart(), "a reset inside a frame is exclusive");
	}
	Check(FrameCanStart(), "the frame is shared again after its reset");
	Check(!TransitionCanStart(), "the frame keeps its share after its reset");
	Check(std::unique_lock(Lock(), std::try_to_lock).owns_lock(), "a frame can also try for exclusive access");
	Check(!TransitionCanStart(), "the share survives a tried reset");
}

void TwoFramesCanResetTogether()
{
	std::atomic<int> started = 0;
	const auto frame = [&] {
		std::shared_lock share(Lock(), std::try_to_lock);
		Check(share.owns_lock(), "both frames start");
		++started;
		while (started != 2) std::this_thread::yield();
		std::lock_guard reset(Lock());
	};
	auto first = OnThread(frame);
	auto second = OnThread(frame);
	Check(first.wait_for(5s) == std::future_status::ready && second.wait_for(5s) == std::future_status::ready,
		"two frames resetting at once must not deadlock");
}

// Frames, resets inside frames, engine startups and file closes all at once.
void Stress()
{
	std::atomic<bool> stop = false;
	std::atomic<int> frames = 0, transitions = 0;
	std::atomic<long long> frameCount = 0, transitionCount = 0;
	const auto exclusive = [&](int ownFrames) {
		Check(++transitions == 1 && frames == ownFrames, "exclusive work must not overlap anything");
		std::this_thread::yield();
		Check(--transitions == 0 && frames == ownFrames, "exclusive work must stay alone");
		++transitionCount;
	};
	std::vector<std::thread> threads;
	for (int worker = 0; worker < 3; ++worker) {
		threads.emplace_back([&, worker] {
			for (unsigned i = 0; !stop; ++i) {
				std::shared_lock share(Lock(), std::try_to_lock);
				if (!share.owns_lock()) {
					std::this_thread::yield();
					continue;
				}
				++frames;
				Check(!transitions, "a frame must not overlap exclusive work");
				++frameCount;
				Check(!transitions, "exclusive work must not start during a frame");
				--frames;
				if (i % 64 == static_cast<unsigned>(worker)) {
					std::lock_guard reset(Lock());
					exclusive(0);
				}
			}
		});
	}
	threads.emplace_back([&] {
		while (!stop) {
			{
				std::lock_guard create(Lock());
				exclusive(0);
			}
			std::this_thread::sleep_for(100us);
		}
	});
	threads.emplace_back([&] {
		while (!stop) {
			if (std::unique_lock close(Lock(), std::try_to_lock); close.owns_lock()) exclusive(0);
			std::this_thread::yield();
		}
	});
	std::this_thread::sleep_for(1s);
	stop = true;
	for (auto& thread : threads) thread.join();
	Check(frameCount > 100 && transitionCount > 100, "the stress run exercised both sides");
	Check(FrameCanStart() && TransitionCanStart(), "nothing stays locked after the stress run");
}

} // namespace

int main()
{
	// A deadlock must fail the build instead of hanging it.
	std::thread([] {
		std::this_thread::sleep_for(30s);
		std::cerr << "FAILED: CUDA lifecycle lock test timed out" << std::endl;
		std::_Exit(1);
	}).detach();

	FramesShareAndTransitionsExclude();
	WaitingTransitionIsNotStarved();
	FrameCanResetItsEffect();
	TwoFramesCanResetTogether();
	Stress();
	std::cout << "CUDA lifecycle lock tests passed" << std::endl;
	std::_Exit(0);
}
