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
