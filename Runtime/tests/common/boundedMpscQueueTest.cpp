#include "common/boundedMpscQueue.hpp"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <memory>
#include <thread>
#include <vector>

namespace {
using namespace visionRuntime;
using namespace std::chrono_literals;
using Queue = common::BoundedMpscQueue<std::unique_ptr<int>>;

TEST(BoundedMpscQueueTest, RejectedMoveOnlyValueCanBeRetriedAndCloseDrains) {
	EXPECT_THROW(Queue(0), std::invalid_argument);
	Queue queue(1);
	auto first = std::make_unique<int>(11);
	auto second = std::make_unique<int>(22);
	EXPECT_EQ(queue.tryPush(std::move(first)), Queue::PushResult::Pushed);
	EXPECT_FALSE(first);
	EXPECT_EQ(queue.tryPush(std::move(second)), Queue::PushResult::Full);
	ASSERT_TRUE(second);
	EXPECT_EQ(**queue.tryPop(), 11);
	EXPECT_EQ(queue.tryPush(std::move(second)), Queue::PushResult::Pushed);
	queue.close();
	auto rejected = std::make_unique<int>(33);
	EXPECT_EQ(queue.tryPush(std::move(rejected)), Queue::PushResult::Closed);
	ASSERT_TRUE(rejected);
	std::uint64_t generation = 0;
	auto next = queue.waitUntil(Queue::Clock::now() + 1s, generation);
	ASSERT_EQ(next.reason, Queue::WaitReason::Data);
	EXPECT_EQ(**next.value, 22);
	EXPECT_EQ(queue.waitUntil(Queue::Clock::now() + 1s, generation).reason, Queue::WaitReason::Closed);
}

TEST(BoundedMpscQueueTest, ControlBeforeWaitIsNotLostAndDeadlineIsAbsolute) {
	Queue queue(1);
	std::uint64_t generation = 0;
	queue.wake();
	EXPECT_EQ(queue.waitUntil(Queue::Clock::now() + 1s, generation).reason, Queue::WaitReason::Control);
	EXPECT_EQ(queue.waitUntil(Queue::Clock::now() - 1ms, generation).reason, Queue::WaitReason::Timeout);
	std::barrier start(2);
	std::jthread producer([&] {
		start.arrive_and_wait();
		queue.wake();
	});
	start.arrive_and_wait();
	EXPECT_EQ(queue.waitUntil(Queue::Clock::now() + 1s, generation).reason, Queue::WaitReason::Control);
}

TEST(BoundedMpscQueueTest, ConcurrentProducersPreserveEveryValueAndPerProducerOrder) {
	using Values = common::BoundedMpscQueue<std::pair<int, int>>;
	Values queue(7);
	std::barrier start(5);
	std::vector<std::jthread> producers;
	for (int producer = 0; producer < 4; ++producer) {
		producers.emplace_back([&, producer] {
			start.arrive_and_wait();
			for (int index = 0; index < 200; ++index) {
				auto value = std::pair{producer, index};
				while (queue.tryPush(std::move(value)) == Values::PushResult::Full) {
					std::this_thread::yield();
				}
			}
		});
	}
	start.arrive_and_wait();
	std::array<int, 4> expected{};
	std::uint64_t generation = 0;
	for (int index = 0; index < 800; ++index) {
		auto next = queue.waitUntil(Values::Clock::now() + 1s, generation);
		ASSERT_EQ(next.reason, Values::WaitReason::Data);
		EXPECT_EQ(next.value->second, expected[next.value->first]++);
	}
	EXPECT_EQ(expected, (std::array{200, 200, 200, 200}));
	EXPECT_LE(queue.highWaterMark(), 7U);
}

TEST(BoundedMpscQueueTest, CloseRaceAccountsForAllAcceptedEntriesAndWakesConsumer) {
	using Values = common::BoundedMpscQueue<int>;
	Values queue(64);
	std::barrier start(3);
	std::vector<int> accepted;
	std::jthread producer([&] {
		start.arrive_and_wait();
		for (int value = 0; value < 64; ++value) {
			int entry = value;
			if (queue.tryPush(std::move(entry)) == Values::PushResult::Pushed) {
				accepted.push_back(value);
			}
		}
	});
	std::jthread closer([&] { start.arrive_and_wait(); queue.close(); });
	start.arrive_and_wait();
	producer.join();
	closer.join();
	std::vector<int> received;
	std::uint64_t generation = 0;
	for (;;) {
		auto next = queue.waitUntil(Values::Clock::now() + 1s, generation);
		if (next.reason == Values::WaitReason::Closed) { break; }
		ASSERT_EQ(next.reason, Values::WaitReason::Data);
		received.push_back(*next.value);
	}
	EXPECT_EQ(received, accepted);
}
} // namespace
