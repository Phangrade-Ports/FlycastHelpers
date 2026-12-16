#pragma once
#include "qa_export_draw.h"
#include "sha256.h"
#include <filesystem>
#include <fstream>
#include <map>
#include <windows.h>
#include <compressapi.h>
#pragma comment(lib, "Cabinet.lib")

namespace qa {
#pragma pack(push, 1)
struct SnapHeader {
	char magic[8];
	uint32_t version;
	uint16_t console, tier;
	uint32_t base, span;
	uint64_t rtc;
	uint32_t count, flags;
	uint64_t size, reserved[2];
};
struct SnapChunk {
	char tag[8];
	uint32_t version;
	uint16_t compression, region;
	uint64_t offset;
	uint32_t stored, raw;
};
#pragma pack(pop)
static_assert(sizeof(SnapHeader) == 64 && sizeof(SnapChunk) == 32);

class SnapshotFile {
	using Bytes = std::vector<uint8_t>;
	std::map<std::pair<std::string,unsigned>,Bytes> data;

	// QASNAP stores raw LZ4 blocks, without a frame header.
	static void lz4(const uint8_t *src, size_t size, Bytes& dst)
	{
		size_t i = 0, j = 0;
		auto length = [&](size_t n) {
			if (n == 15) {
				uint8_t v;
				do {
					check(i < size,"Short LZ4 length");
					v = src[i++];
					n += v;
				} while (v == 255);
			}
			return n;
		};
		while (i < size) {
			unsigned token = src[i++];
			size_t n = length(token >> 4);
			check(n <= size-i && n <= dst.size()-j,"Bad LZ4 literal");
			memcpy(dst.data()+j,src+i,n);
			i += n;
			j += n;
			if (i == size) break;
			check(size-i >= 2,"Short LZ4 offset");
			size_t back = src[i] | (src[i+1] << 8);
			i += 2;
			n = 4 + length(token & 15);
			check(back && back <= j && n <= dst.size()-j,"Bad LZ4 match");
			while (n--) { dst[j] = dst[j-back]; ++j; }
		}
		check(j == dst.size(),"Wrong LZ4 size");
	}

public:
	SnapHeader header{};
	const Bytes& get(const std::string& tag, unsigned region = 0, bool optional = false) const
	{
		static const Bytes empty;
		auto it = data.find({tag,region});
		if (it != data.end()) return it->second;
		if (optional) return empty;
		throw std::runtime_error("Missing snapshot chunk " + tag);
	}

	void read(const std::filesystem::path& path)
	{
		const auto size = std::filesystem::file_size(path);
		check(size >= 96 && size <= (1ull << 30),"Invalid snapshot size");
		Bytes file(size);
		std::ifstream in(path,std::ios::binary);
		check(bool(in.read(reinterpret_cast<char *>(file.data()),size)),"Cannot read snapshot");
		auto digest = research::sha256(file.data(),size-32);
		check(!memcmp(digest.data(),file.data()+size-32,32),"Snapshot SHA-256 mismatch");
		memcpy(&header,file.data(),64);
		auto& h = header;
		check(!memcmp(h.magic,"QASNAP01",8) && h.version == 1 && h.console == 1 && !(h.flags & 1)
				&& h.size == size && h.count <= 65536 && 64ull+32ull*h.count <= size-32,
				"Invalid Dreamcast QASNAP01 header");
		check(h.tier == 2 && h.span && h.span <= 60 && h.span <= UINT32_MAX-h.base,
				"Expected a Dreamcast TIER_GPUPACK snapshot (1-60 frames)");
		uint64_t total = 0;
		std::vector<std::pair<uint64_t,uint64_t>> ranges;
		for (unsigned i = 0; i < h.count; ++i) {
			SnapChunk c;
			memcpy(&c,file.data()+64+32*i,32);
			total += c.raw;
			check(c.version == 1 && c.offset % 16 == 0 && c.offset >= 64+32*h.count
					&& c.offset <= size-32 && c.stored && c.stored <= size-32-c.offset
					&& c.raw && total <= (1ull << 30),"Invalid snapshot directory");
			ranges.emplace_back(c.offset,c.offset+c.stored);
			std::string tag(c.tag,strnlen(c.tag,8));
			auto& bytes = data[{tag,c.region}];
			check(bytes.empty(),"Duplicate snapshot chunk");
			auto src = file.data()+c.offset;
			bytes.resize(c.raw);
			if (!c.compression) {
				check(c.raw == c.stored,"Wrong uncompressed chunk size");
				memcpy(bytes.data(),src,c.raw);
			} else if (c.compression == 1) {
				lz4(src,c.stored,bytes);
			} else {
				DECOMPRESSOR_HANDLE decoder;
				check(c.compression == 2 && CreateDecompressor(COMPRESS_ALGORITHM_XPRESS,nullptr,&decoder),
						"Unsupported snapshot compression");
				SIZE_T written = 0;
				bool ok = Decompress(decoder,src,c.stored,bytes.data(),bytes.size(),&written);
				CloseDecompressor(decoder);
				check(ok && written == c.raw,"Bad XPRESS chunk");
			}
		}
		std::sort(ranges.begin(),ranges.end());
		for (size_t i = 1; i < ranges.size(); ++i)
			check(ranges[i-1].second <= ranges[i].first,"Overlapping snapshot chunks");
		const auto& bytes = get("META");
		auto meta = json::parse(bytes.begin(),bytes.end());
		check(meta.at("schema") == "phangrade.qa_snapshot.v1" && meta.at("tier") == h.tier
				&& meta.at("base_vblank") == h.base && meta.at("ram_byte_order") == "little",
				"Invalid Dreamcast snapshot metadata");
	}
};
}
