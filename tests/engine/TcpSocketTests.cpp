#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include "editorProtocol/TcpSocket.h"

using SFE::EditorProtocol::TcpSocket;
using namespace std::chrono_literals;

namespace {
	constexpr uint16_t kPort = 47121;
}

// A program that serves nobody ends all the same: whoever waits for a client, or for a client's bytes, comes out of it as
// the socket is closed by another thread.
TEST(TcpSocket, ClosedItLetsGoOfWhoeverWaitsOnIt) {
	TcpSocket listening;
	ASSERT_TRUE(listening.listen(kPort));
	TcpSocket nobody;
	auto waiting = std::async(std::launch::async, [&] { return listening.acceptClient(nobody); });
	EXPECT_EQ(waiting.wait_for(100ms), std::future_status::timeout);
	listening.close();
	ASSERT_EQ(waiting.wait_for(5s), std::future_status::ready);
	EXPECT_FALSE(waiting.get());

	ASSERT_TRUE(listening.listen(kPort));
	TcpSocket client, served;
	ASSERT_TRUE(client.connectTo("127.0.0.1", kPort));
	ASSERT_TRUE(listening.acceptClient(served));
	auto reading = std::async(std::launch::async, [&] {
		std::vector<uint8_t> bytes;
		size_t many = 0;
		return served.recvSome(bytes, 16, many) && many > 0;
	});
	EXPECT_EQ(reading.wait_for(100ms), std::future_status::timeout);
	served.close();
	ASSERT_EQ(reading.wait_for(5s), std::future_status::ready);
	EXPECT_FALSE(reading.get());
}

// Closed while another thread is sending through it to one who takes nothing: the send ends, and the socket is not given
// back before it has -- what is opened next has its number, and had the rest of the packet written into it.
TEST(TcpSocket, ClosedUnderASendItEndsTheSendFirst) {
	TcpSocket listening;
	ASSERT_TRUE(listening.listen(kPort));
	const std::vector<uint8_t> bytes(4 * 1024 * 1024, 7);
	for (int round = 0; round < 8; ++round) {
		TcpSocket client, served;
		ASSERT_TRUE(client.connectTo("127.0.0.1", kPort));
		ASSERT_TRUE(listening.acceptClient(served));
		// One packet after another till one fails: how many the system takes in before a send has to wait is its own.
		auto sending = std::async(std::launch::async, [&] {
			while (served.sendAll(bytes.data(), bytes.size())) {}
		});
		std::this_thread::sleep_for(50ms);
		const auto from = std::chrono::steady_clock::now();
		served.close();
		EXPECT_LT(std::chrono::steady_clock::now() - from, 1s) << "it waited for the send to give up by itself";
		// One opened at once, as a rule under the number the closed one had: nothing comes to it.
		TcpSocket next, other;
		ASSERT_TRUE(next.connectTo("127.0.0.1", kPort));
		ASSERT_TRUE(listening.acceptClient(other));
		ASSERT_EQ(sending.wait_for(10s), std::future_status::ready);
		EXPECT_FALSE(served.isConnected());
		ASSERT_TRUE(other.sendAll(bytes.data(), 1));
		std::vector<uint8_t> got;
		size_t many = 0;
		ASSERT_TRUE(next.recvSome(got, 4096, many));
		EXPECT_EQ(many, 1u);
	}
}

TEST(TcpSocket, OneWhoHasGoneIsAFailedSendAndNoMore) {
	TcpSocket listening;
	ASSERT_TRUE(listening.listen(kPort));
	TcpSocket client, served;
	ASSERT_TRUE(client.connectTo("127.0.0.1", kPort));
	ASSERT_TRUE(listening.acceptClient(served));
	const std::vector<uint8_t> bytes(64 * 1024, 7);
	EXPECT_TRUE(served.sendAll(bytes.data(), bytes.size()));
	client.close();
	bool sent = true;
	for (int i = 0; i < 200 && sent; ++i) {
		sent = served.sendAll(bytes.data(), bytes.size());
		std::this_thread::sleep_for(5ms);
	}
	EXPECT_FALSE(sent);
	EXPECT_FALSE(served.isConnected());
}
