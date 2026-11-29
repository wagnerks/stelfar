#include "hotPatchModule/ProgramDatabase.h"

#include <algorithm>
#include <cstring>

namespace SFE::HotPatch {
	namespace {
		// Microsoft C/C++ MSF 7.00: the file is cut into pages of one size, grouped into streams; the directory says which
		// pages each stream is, and the root page list where the directory is.
		constexpr char kSignature[] = "Microsoft C/C++ MSF 7.00\r\n\032DS\0\0";

		uint32_t pagesFor(uint32_t size, uint32_t pageSize) {
			return (size + pageSize - 1u) / pageSize;
		}

		template <typename T>
		T at(const std::vector<char>& bytes, size_t offset) {
			T value{};
			if (offset + sizeof(T) <= bytes.size()) {
				std::memcpy(&value, bytes.data() + offset, sizeof(T));
			}
			return value;
		}

		std::string stringAt(const std::vector<char>& bytes, size_t& offset) {
			const size_t begin = offset;
			while (offset < bytes.size() && bytes[offset] != '\0') {
				++offset;
			}
			std::string text(bytes.data() + begin, offset - begin);
			++offset;
			return text;
		}
	}

	bool ProgramDatabase::open(const std::filesystem::path& path, std::string& error) {
		mFile = std::ifstream(path, std::ios::binary);
		mStreams.clear();
		if (!mFile) {
			error = "cannot open " + path.string();
			return false;
		}
		char header[56]{};
		mFile.read(header, sizeof(header));
		if (!mFile || std::memcmp(header, kSignature, sizeof(kSignature)) != 0) {
			error = path.string() + " is not a program database";
			return false;
		}
		std::memcpy(&mPageSize, header + 32, 4);
		uint32_t directorySize = 0;
		std::memcpy(&directorySize, header + 44, 4);
		if (mPageSize < 512 || mPageSize > 65536) {
			error = path.string() + ": a page of " + std::to_string(mPageSize) + " bytes";
			return false;
		}

		// The pages the directory is on, listed on the pages the header lists.
		const uint32_t directoryPages = pagesFor(directorySize, mPageSize);
		const uint32_t indexPages = pagesFor(directoryPages * 4, mPageSize);
		std::vector<uint32_t> indexPageList(indexPages);
		mFile.seekg(52);
		mFile.read(reinterpret_cast<char*>(indexPageList.data()), indexPages * 4);
		std::vector<uint32_t> directoryPageList(directoryPages);
		for (uint32_t i = 0, k = 0; i < indexPages; ++i) {
			const uint32_t count = std::min(mPageSize / 4, directoryPages - k);
			mFile.seekg(std::streamoff(indexPageList[i]) * mPageSize);
			mFile.read(reinterpret_cast<char*>(directoryPageList.data() + k), count * 4);
			k += count;
		}
		std::vector<char> directory(size_t(directoryPages) * mPageSize);
		for (uint32_t i = 0; i < directoryPages; ++i) {
			mFile.seekg(std::streamoff(directoryPageList[i]) * mPageSize);
			mFile.read(directory.data() + size_t(i) * mPageSize, mPageSize);
		}
		if (!mFile) {
			error = path.string() + ": its directory cannot be read";
			return false;
		}
		directory.resize(directorySize);

		// The directory: the stream count, each stream's size, then each stream's pages.
		const uint32_t count = at<uint32_t>(directory, 0);
		mStreams.resize(count);
		size_t offset = 4;
		for (Stream& s : mStreams) {
			s.size = at<uint32_t>(directory, offset);
			if (s.size == 0xFFFFFFFF) {
				s.size = 0;
			}
			offset += 4;
		}
		for (Stream& s : mStreams) {
			s.pages.resize(pagesFor(s.size, mPageSize));
			for (uint32_t& page : s.pages) {
				page = at<uint32_t>(directory, offset);
				offset += 4;
			}
		}
		if (offset > directory.size() || mStreams.size() < 4) {
			error = path.string() + ": a broken directory";
			return false;
		}

		// The info stream: version, time stamp, age, then the GUID.
		const auto info = stream(1);
		if (info.size() < 28) {
			error = path.string() + ": no info stream";
			return false;
		}
		std::memcpy(mGuid.data(), info.data() + 12, 16);
		return true;
	}

	std::vector<char> ProgramDatabase::stream(size_t index) {
		if (index >= mStreams.size()) {
			return {};
		}
		const Stream& s = mStreams[index];
		std::vector<char> data(s.pages.size() * size_t(mPageSize));
		for (size_t i = 0; i < s.pages.size(); ++i) {
			mFile.seekg(std::streamoff(s.pages[i]) * mPageSize);
			mFile.read(data.data() + i * mPageSize, mPageSize);
		}
		mFile.clear();
		data.resize(s.size);
		return data;
	}

	std::vector<ProgramDatabase::Module> ProgramDatabase::modules() {
		std::vector<Module> modules;
		// The debug info stream: its header (llvm.org/docs/PDB/DbiStream.html), then the module info substream, one record
		// a module: 64 bytes, its object file's name and its library's (or its own again), padded to 4.
		const auto dbi = stream(3);
		if (dbi.size() < 64 || at<int32_t>(dbi, 0) != -1) {
			return modules;
		}
		const uint32_t moduleInfoSize = at<uint32_t>(dbi, 24);
		size_t offset = 64;
		const size_t end = std::min(dbi.size(), size_t(64) + moduleInfoSize);
		while (offset + 64 <= end) {
			offset += 64;
			const std::string object = stringAt(dbi, offset);
			const std::string library = stringAt(dbi, offset);
			offset = (offset + 3) & ~size_t(3);
			Module m;
			m.object = std::filesystem::path(object);
			if (library != object) {
				m.library = std::filesystem::path(library);
			}
			modules.push_back(std::move(m));
		}
		return modules;
	}
}
