#include "TcpSocket.h"

#include <chrono>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using native_socket_t = SOCKET;
static constexpr native_socket_t kInvalidSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using native_socket_t = int;
static constexpr native_socket_t kInvalidSocket = -1;
#endif

namespace SFE::EditorProtocol {

	static void tuneSocketBuffers(native_socket_t sock)
	{
		int bufSize = 16 * 1024 * 1024;
		setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
		setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&bufSize), sizeof(bufSize));
#ifdef _WIN32
		DWORD sendTimeoutMs = 5000;
		setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeoutMs), sizeof(sendTimeoutMs));
#endif
	}

	static void closeSocket(native_socket_t sock)
	{
#ifdef _WIN32
		closesocket(sock);
#else
		::close(sock);
#endif
	}

	// Nothing more goes through it either way, and it is still ours: a thread waiting on it -- for room to send, for bytes,
	// for a client -- comes out of its wait. Shut down, it lets go of them by itself but on Windows, where what waits
	// already waits on (a send up to its timeout, the rest for good) till it is cancelled.
	static void endBothWays(native_socket_t sock)
	{
#ifdef _WIN32
		::shutdown(sock, SD_BOTH);
		CancelIoEx(reinterpret_cast<HANDLE>(sock), nullptr);
#else
		::shutdown(sock, SHUT_RDWR);
#endif
	}

	// One who has gone is a failed send, not a signal that ends the program (MSG_NOSIGNAL; Windows has no such signal).
#ifdef _WIN32
	static constexpr int kSendFlags = 0;
#else
	static constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

	static bool sNetworkReady = false;

	TcpSocket::~TcpSocket()
	{
		close();
	}

	bool TcpSocket::initNetwork()
	{
#ifdef _WIN32
		if (sNetworkReady) {
			return true;
		}
		WSADATA wsa{};
		if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
			return false;
		}
		sNetworkReady = true;
#endif
		return true;
	}

	void TcpSocket::shutdownNetwork()
	{
#ifdef _WIN32
		if (sNetworkReady) {
			WSACleanup();
			sNetworkReady = false;
		}
#endif
	}

	void TcpSocket::close()
	{
		constexpr auto kNone = static_cast<uintptr_t>(kInvalidSocket);
		std::lock_guard closing(mCloseMutex);
		mConnected = false;
		const auto open = mSocket.load();
		const auto listening = mListenSocket.load();
		if (open == kNone && listening == kNone) {
			return;
		}
		// Given back only once nobody is on it: its number goes to whatever is opened next, a file or another's connection,
		// and what was left of a packet went there. Ended again till they are off: one may have been just about to wait.
		std::unique_lock sending(mSendMutex, std::defer_lock);
		std::unique_lock receiving(mReceiveMutex, std::defer_lock);
		while (std::try_lock(sending, receiving) != -1) {
			for (const auto number : { open, listening }) {
				if (number != kNone) {
					endBothWays(static_cast<native_socket_t>(number));
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		for (auto* number : { &mSocket, &mListenSocket }) {
			if (const auto mine = number->exchange(kNone); mine != kNone) {
				endBothWays(static_cast<native_socket_t>(mine));
				closeSocket(static_cast<native_socket_t>(mine));
			}
		}
	}

	bool TcpSocket::listen(uint16_t port)
	{
		close();
		if (!initNetwork()) {
			return false;
		}

		native_socket_t sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (sock == kInvalidSocket) {
			return false;
		}

		int yes = 1;
		setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		// This machine alone: whoever drives a running program -- an editor, a script -- runs beside it, and a port open to
		// the network would have the firewall ask about every new build.
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(port);
		if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
			closeSocket(sock);
			return false;
		}
		if (::listen(sock, 1) != 0) {
			closeSocket(sock);
			return false;
		}

		mListenSocket = static_cast<uintptr_t>(sock);
		return true;
	}

	bool TcpSocket::acceptClient(TcpSocket& client)
	{
		std::lock_guard lock(mReceiveMutex);
		if (mListenSocket == static_cast<uintptr_t>(kInvalidSocket)) {
			return false;
		}
		sockaddr_in addr{};
		socklen_t len = sizeof(addr);
		native_socket_t clientSock = ::accept(static_cast<native_socket_t>(mListenSocket.load()), reinterpret_cast<sockaddr*>(&addr), &len);
		if (clientSock == kInvalidSocket) {
			return false;
		}
		client.close();
		client.mSocket = static_cast<uintptr_t>(clientSock);
		client.mConnected = true;
		client.mLoopback = (ntohl(addr.sin_addr.s_addr) >> 24) == 127;
		tuneSocketBuffers(clientSock);
#ifdef _WIN32
		{
			BOOL nodelay = TRUE;
			setsockopt(clientSock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
		}
#endif
		return true;
	}

	bool TcpSocket::connectTo(const char* host, uint16_t port)
	{
		close();
		if (!initNetwork()) {
			return false;
		}

		native_socket_t sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (sock == kInvalidSocket) {
			return false;
		}

		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_port = htons(port);
		if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
			closeSocket(sock);
			return false;
		}

		if (::connect(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
			closeSocket(sock);
			return false;
		}

		mSocket = static_cast<uintptr_t>(sock);
		mConnected = true;
		tuneSocketBuffers(sock);
#ifdef _WIN32
		{
			BOOL nodelay = TRUE;
			setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
		}
#endif
		return true;
	}

	bool TcpSocket::sendAll(const uint8_t* data, size_t size)
	{
		std::lock_guard lock(mSendMutex);
		if (!mConnected || mSocket == static_cast<uintptr_t>(kInvalidSocket)) {
			return false;
		}
		size_t sent = 0;
		while (sent < size) {
			const int chunk = ::send(static_cast<native_socket_t>(mSocket.load()), reinterpret_cast<const char*>(data + sent), static_cast<int>(size - sent), kSendFlags);
			if (chunk <= 0) {
				mConnected = false;
				return false;
			}
			sent += static_cast<size_t>(chunk);
		}
		return true;
	}

	void TcpSocket::setReceiveBufferSize(int bytes)
	{
		if (mSocket == static_cast<uintptr_t>(kInvalidSocket)) {
			return;
		}
		setsockopt(static_cast<native_socket_t>(mSocket.load()), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&bytes), sizeof(bytes));
	}

	bool TcpSocket::recvSome(std::vector<uint8_t>& buffer, size_t maxBytes, size_t& received)
	{
		std::lock_guard lock(mReceiveMutex);
		received = 0;
		if (!mConnected || mSocket == static_cast<uintptr_t>(kInvalidSocket)) {
			return false;
		}
		buffer.resize(maxBytes);
		const int chunk = ::recv(static_cast<native_socket_t>(mSocket.load()), reinterpret_cast<char*>(buffer.data()), static_cast<int>(maxBytes), 0);
		if (chunk == 0) {
			mConnected = false;
			return false;
		}
		if (chunk < 0) {
#ifdef _WIN32
			if (WSAGetLastError() == WSAEWOULDBLOCK) {
				buffer.clear();
				return true;
			}
#endif
			mConnected = false;
			return false;
		}
		received = static_cast<size_t>(chunk);
		buffer.resize(received);
		return true;
	}

} // namespace SFE::EditorProtocol
