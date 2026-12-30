#include "FrameCapture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "core/Engine.h"
#include "core/FileSystem.h"
#include "logsModule/logger.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/DeviceThread.h"

namespace SFE::Render {
	namespace {
		// A PNG's pixels are a zlib stream. It is deflated here with no library: each row filtered first by whichever of
		// PNG's five filters leaves its bytes smallest (nearest zero), then one deflate block of fixed Huffman codes whose
		// repeats are found by a hash of their first three bytes and a short chain back through the 32 KB window -- about
		// what zlib's fastest levels make of a picture, in a page of code. An opaque picture is written without its alpha.
		uint32_t crc32Of(const uint8_t* data, const size_t len, uint32_t crc = 0xFFFFFFFFu) {
			static const auto table = [] {
				std::array<uint32_t, 256> made{};
				for (uint32_t n = 0; n < 256; ++n) {
					uint32_t c = n;
					for (int k = 0; k < 8; ++k) {
						c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
					}
					made[n] = c;
				}
				return made;
			}();
			for (size_t i = 0; i < len; ++i) {
				crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
			}
			return crc;
		}

		uint32_t adler32Of(const uint8_t* data, const size_t len) {
			uint32_t a = 1;
			uint32_t b = 0;
			// 5552 bytes at most between the remainders: b cannot pass 2^32 before it.
			for (size_t first = 0; first < len; first += 5552) {
				const size_t last = (std::min)(len, first + 5552);
				for (size_t i = first; i < last; ++i) {
					a += data[i];
					b += a;
				}
				a %= 65521u;
				b %= 65521u;
			}
			return (b << 16) | a;
		}

		// Bits into bytes, the first bit the lowest, as deflate packs them.
		struct Bits {
			std::vector<uint8_t>& out;
			uint64_t pending = 0;
			int count = 0;
			void put(const uint32_t value, const int n) {
				pending |= static_cast<uint64_t>(value) << count;
				count += n;
				while (count >= 8) {
					out.push_back(static_cast<uint8_t>(pending & 0xFFu));
					pending >>= 8;
					count -= 8;
				}
			}
			// A Huffman code, which goes in from its highest bit.
			void code(const uint32_t value, const int n) {
				uint32_t turned = 0;
				for (int k = 0; k < n; ++k) {
					turned |= ((value >> k) & 1u) << (n - 1 - k);
				}
				put(turned, n);
			}
			void flush() {
				if (count > 0) {
					out.push_back(static_cast<uint8_t>(pending & 0xFFu));
				}
				pending = 0;
				count = 0;
			}
		};

		// The fixed Huffman code of a literal or length symbol (RFC 1951, 3.2.6).
		void symbol(Bits& bits, const int value) {
			if (value < 144) {
				bits.code(0x30u + value, 8);
			}
			else if (value < 256) {
				bits.code(0x190u + (value - 144), 9);
			}
			else if (value < 280) {
				bits.code(value - 256, 7);
			}
			else {
				bits.code(0xC0u + (value - 280), 8);
			}
		}

		constexpr uint16_t kLengthBase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
		constexpr uint8_t kLengthExtra[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
		constexpr uint16_t kDistanceBase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097,
			6145, 8193, 12289, 16385, 24577 };
		constexpr uint8_t kDistanceExtra[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

		std::vector<uint8_t> deflate(const std::vector<uint8_t>& data) {
			constexpr int kHashBits = 15;
			constexpr size_t kWindow = 32768;
			constexpr int kChain = 12;
			constexpr size_t kLongest = 258;
			std::vector<uint8_t> out;
			out.reserve(data.size() / 2 + 64);
			Bits bits{ out };
			bits.put(1, 1); // the last block
			bits.put(1, 2); // of fixed codes
			const size_t n = data.size();
			std::vector<int64_t> head(size_t{ 1 } << kHashBits, -1);
			std::vector<int64_t> before(kWindow, -1);
			const auto hash = [&](const size_t at) {
				const uint32_t three = data[at] | (data[at + 1] << 8) | (data[at + 2] << 16);
				return (three * 2654435761u) >> (32 - kHashBits);
			};
			const auto remember = [&](const size_t at) {
				if (at + 2 < n) {
					const auto h = hash(at);
					before[at & (kWindow - 1)] = head[h];
					head[h] = static_cast<int64_t>(at);
				}
			};
			size_t at = 0;
			while (at < n) {
				size_t best = 0;
				size_t distance = 0;
				if (at + 2 < n) {
					const size_t most = (std::min)(kLongest, n - at);
					int64_t from = head[hash(at)];
					for (int link = 0; link < kChain && from >= 0 && at - static_cast<size_t>(from) < kWindow; ++link) {
						const auto* a = data.data() + from;
						const auto* b = data.data() + at;
						size_t length = 0;
						while (length < most && a[length] == b[length]) {
							++length;
						}
						if (length > best) {
							best = length;
							distance = at - static_cast<size_t>(from);
							if (length == most) {
								break;
							}
						}
						from = before[static_cast<size_t>(from) & (kWindow - 1)];
					}
				}
				if (best >= 3) {
					int l = 28;
					while (kLengthBase[l] > best) {
						--l;
					}
					symbol(bits, 257 + l);
					bits.put(static_cast<uint32_t>(best - kLengthBase[l]), kLengthExtra[l]);
					int d = 29;
					while (kDistanceBase[d] > distance) {
						--d;
					}
					bits.code(static_cast<uint32_t>(d), 5);
					bits.put(static_cast<uint32_t>(distance - kDistanceBase[d]), kDistanceExtra[d]);
					for (size_t k = 0; k < best; ++k) {
						remember(at + k);
					}
					at += best;
				}
				else {
					symbol(bits, data[at]);
					remember(at);
					++at;
				}
			}
			symbol(bits, 256);
			bits.flush();
			return out;
		}

		uint8_t paeth(const int a, const int b, const int c) {
			const int p = a + b - c;
			const int pa = std::abs(p - a);
			const int pb = std::abs(p - b);
			const int pc = std::abs(p - c);
			return static_cast<uint8_t>(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
		}

		// The rows filtered, each prefixed with its filter: the one whose bytes, read as signed, add up nearest zero.
		std::vector<uint8_t> filtered(const std::vector<uint8_t>& pixels, const size_t rowBytes, const int height, const size_t step) {
			std::vector<uint8_t> raw;
			raw.reserve((rowBytes + 1u) * static_cast<size_t>(height));
			std::vector<uint8_t> trial[5];
			const std::vector<uint8_t> none(rowBytes, 0);
			for (int y = 0; y < height; ++y) {
				const uint8_t* row = pixels.data() + rowBytes * static_cast<size_t>(y);
				const uint8_t* up = y > 0 ? row - rowBytes : none.data();
				size_t bestSum = SIZE_MAX;
				int best = 0;
				for (int filter = 0; filter < 5; ++filter) {
					auto& out = trial[filter];
					out.resize(rowBytes);
					size_t sum = 0;
					for (size_t i = 0; i < rowBytes; ++i) {
						const int a = i >= step ? row[i - step] : 0;
						const int b = up[i];
						const int c = i >= step ? up[i - step] : 0;
						const int predicted = filter == 0 ? 0 : filter == 1 ? a : filter == 2 ? b : filter == 3 ? (a + b) / 2 : paeth(a, b, c);
						out[i] = static_cast<uint8_t>(row[i] - predicted);
						sum += static_cast<size_t>(std::abs(static_cast<int8_t>(out[i])));
					}
					if (sum < bestSum) {
						bestSum = sum;
						best = filter;
					}
				}
				raw.push_back(static_cast<uint8_t>(best));
				raw.insert(raw.end(), trial[best].begin(), trial[best].end());
			}
			return raw;
		}

		void putBigEndian32(std::vector<uint8_t>& out, const uint32_t value) {
			out.push_back(static_cast<uint8_t>(value >> 24));
			out.push_back(static_cast<uint8_t>(value >> 16));
			out.push_back(static_cast<uint8_t>(value >> 8));
			out.push_back(static_cast<uint8_t>(value));
		}

		void putChunk(std::vector<uint8_t>& out, const char (&type)[5], const std::vector<uint8_t>& data) {
			putBigEndian32(out, static_cast<uint32_t>(data.size()));
			const size_t crcStart = out.size();
			out.insert(out.end(), type, type + 4);
			out.insert(out.end(), data.begin(), data.end());
			putBigEndian32(out, crc32Of(out.data() + crcStart, out.size() - crcStart) ^ 0xFFFFFFFFu);
		}
	}

	std::vector<uint8_t> encodePng(const std::vector<uint8_t>& rgba, const int width, const int height) {
		if (width <= 0 || height <= 0) {
			return {};
		}
		const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
		if (rgba.size() < pixels * 4u) {
			LogsModule::Logger::LOG_ERROR("FrameCapture: pixel buffer too small for %dx%d", width, height);
			return {};
		}

		// Opaque: its colours alone.
		bool opaque = true;
		for (size_t p = 0; p < pixels && opaque; ++p) {
			opaque = rgba[p * 4u + 3u] == 255;
		}
		const size_t step = opaque ? 3u : 4u;
		std::vector<uint8_t> colours;
		if (opaque) {
			colours.resize(pixels * 3u);
			for (size_t p = 0; p < pixels; ++p) {
				std::memcpy(colours.data() + p * 3u, rgba.data() + p * 4u, 3u);
			}
		}
		const auto raw = filtered(opaque ? colours : rgba, static_cast<size_t>(width) * step, height, step);

		std::vector<uint8_t> zlib = { 0x78, 0x01 }; // deflate, a 32 KB window, no dictionary
		const auto deflated = deflate(raw);
		zlib.insert(zlib.end(), deflated.begin(), deflated.end());
		putBigEndian32(zlib, adler32Of(raw.data(), raw.size()));

		std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
		{
			std::vector<uint8_t> ihdr;
			putBigEndian32(ihdr, static_cast<uint32_t>(width));
			putBigEndian32(ihdr, static_cast<uint32_t>(height));
			ihdr.push_back(8); // bit depth
			ihdr.push_back(opaque ? 2 : 6); // colour type: RGB or RGBA
			ihdr.push_back(0); // compression
			ihdr.push_back(0); // filter
			ihdr.push_back(0); // interlace
			putChunk(png, "IHDR", ihdr);
		}
		putChunk(png, "IDAT", zlib);
		putChunk(png, "IEND", {});
		return png;
	}

	bool writePng(const std::string& path, const std::vector<uint8_t>& rgba, const int width, const int height) {
		const auto png = encodePng(rgba, width, height);
		if (png.empty()) {
			return false;
		}
		std::error_code ec;
		const std::filesystem::path out(path);
		if (out.has_parent_path()) {
			std::filesystem::create_directories(out.parent_path(), ec);
		}
		std::ofstream file(out, std::ios::binary | std::ios::trunc);
		if (!file) {
			LogsModule::Logger::LOG_ERROR("FrameCapture: cannot open %s", path.c_str());
			return false;
		}
		file.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
		if (!file) {
			LogsModule::Logger::LOG_ERROR("FrameCapture: write failed %s", path.c_str());
			return false;
		}
		return true;
	}

	uint32_t crcOfPixels(const std::vector<uint8_t>& rgba) {
		return crc32Of(rgba.data(), rgba.size()) ^ 0xFFFFFFFFu;
	}

	namespace {
		// The device's thread.
		void readPresented(FramePixels& into) {
			auto* rhi = Engine::instance() ? Engine::instance()->rhi() : nullptr;
			if (!rhi) {
				LogsModule::Logger::LOG_ERROR("FrameCapture: no RHI");
			}
			else if (!rhi->readbackTexture(rhi->presentSourceTexture(), into.rgba, into.width, into.height)) {
				into = {};
				LogsModule::Logger::LOG_ERROR("FrameCapture: reading the present source failed (%s)", graphicsBackendName(rhi->backend()));
			}
		}
	}

	Tasks::Handle readFrame(std::shared_ptr<FramePixels> into) {
		return DeviceThread::post([into = std::move(into)] { readPresented(*into); }, "Frame read");
	}

	bool captureFrameToPng(const std::string& path) {
		FramePixels frame;
		// Read where the device is (DeviceThread), from whichever thread asks.
		DeviceThread::run([&] { readPresented(frame); }, "Frame capture");
		if (frame.rgba.empty()) {
			return false;
		}

		// A relative path is under the application's root, as every write is: a picture never lands among the engine's
		// assets, even where the engine's folder has a file of that name.
		const std::filesystem::path requested(path);
		const std::string resolved = requested.is_absolute()
			? requested.string()
			: (FileSystem::root() / requested).lexically_normal().string();

		if (!writePng(resolved, frame.rgba, frame.width, frame.height)) {
			return false;
		}
		LogsModule::Logger::LOG_INFO("FrameCapture: wrote %s (%dx%d, %s)",
			resolved.c_str(), frame.width, frame.height, graphicsBackendName(Engine::instance()->rhi()->backend()));
		return true;
	}
}
