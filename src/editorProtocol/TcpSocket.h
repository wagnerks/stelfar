#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace SFE::EditorProtocol {

	class TcpSocket {
	public:
		TcpSocket() = default;
		~TcpSocket();

		TcpSocket(const TcpSocket&) = delete;
		TcpSocket& operator=(const TcpSocket&) = delete;

		static bool initNetwork();
		static void shutdownNetwork();

		bool listen(uint16_t port);
		bool acceptClient(TcpSocket& client);
		bool connectTo(const char* host, uint16_t port);
		// From any thread: a send, a receive or a wait for a client going on on another ends first, and says it failed.
		void close();

		bool isConnected() const { return mConnected; }
		// An accepted client on this same machine.
		bool isLoopback() const { return mLoopback; }
		bool sendAll(const uint8_t* data, size_t size);
		bool recvSome(std::vector<uint8_t>& buffer, size_t maxBytes, size_t& received);
		void setReceiveBufferSize(int bytes);

		uintptr_t nativeHandle() const { return mSocket; }

	private:
		std::atomic<uintptr_t> mSocket{ static_cast<uintptr_t>(-1) };
		std::atomic<uintptr_t> mListenSocket{ static_cast<uintptr_t>(-1) };
		std::atomic<bool> mConnected{ false };
		std::atomic<bool> mLoopback{ false };
		// Whose number it is is settled under all three: one closing at a time, and none while a call is on it.
		std::mutex mCloseMutex;
		std::mutex mSendMutex;      // held through a send
		std::mutex mReceiveMutex;   // held through a receive and a wait for a client
	};

} // namespace SFE::EditorProtocol
