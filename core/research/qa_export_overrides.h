#pragma once
#include "qa_export_cli.h"
#include "imgread/isofs.h"
#include "hw/sh4/sh4_mem.h"
#include <memory>

extern Disc *disc;
namespace qa {
struct Poke {
	uint32_t offset, width, value, first, last;

	static uint32_t parseInt(const std::string& s, int base)
	{
		size_t end;
		auto v = std::stoull(s,&end,base);
		if (end != s.size() || v > UINT32_MAX) throw std::invalid_argument("Invalid QA integer");
		return uint32_t(v);
	}
	explicit Poke(const std::string& s)
	{
		auto eq = s.find('='), colon = s.find(':'), at = s.find('@'), end = s.find(':',at);
		if (!(eq < colon && colon < at && at < s.size()))
			throw std::invalid_argument("Expected address=type:value@vblank[:end]");
		offset = (parseInt(s.substr(0,eq),16) & 0x1fffffff) - 0x0c000000;
		auto type = s.substr(eq+1,colon-eq-1);
		width = type == "u8" ? 1 : type == "u16" ? 2 : type == "u32" ? 4 : 0;
		value = parseInt(s.substr(colon+1,at-colon-1),0);
		first = number(s.substr(at+1,end-at-1));
		last = end == std::string::npos ? first : number(s.substr(end+1));
		if (!width || offset > 16777216-width || value >= (1ull << (width*8)) || !first || last < first)
			throw std::invalid_argument("Invalid Dreamcast RAM poke");
	}
	void apply(uint32_t v) const
	{
		if (v >= first && v <= last) memcpy(&mem_b[offset],&value,width);
	}
};

struct Overlay {
	uint32_t start;
	std::vector<uint8_t> data;

	static std::unique_ptr<IsoFs::Entry> lookup(IsoFs& iso, std::string name)
	{
		std::replace(name.begin(),name.end(),'\\','/');
		std::unique_ptr<IsoFs::Entry> entry(iso.getRoot());
		for (const auto& part : std::filesystem::u8path(name).relative_path()) {
			if (!entry || !entry->isDirectory()) throw std::invalid_argument("Invalid ISO path " + name);
			std::unique_ptr<IsoFs::Entry> next;
			for (auto e : static_cast<IsoFs::Directory *>(entry.get())->list()) {
				auto key = e->getName().substr(0,e->getName().find(';'));
				if (!_stricmp(key.c_str(),part.u8string().c_str())) next.reset(e);
				else delete e;
			}
			entry = std::move(next);
		}
		if (!entry || entry->isDirectory()) throw std::invalid_argument("No ISO file " + name);
		return entry;
	}

	explicit Overlay(const std::string& spec)
	{
		auto eq = spec.find('=');
		if (!disc || eq == std::string::npos) throw std::invalid_argument("Expected ISO source=destination");
		IsoFs iso(disc);
		auto src = lookup(iso,spec.substr(0,eq));
		start = src->getStartFAD();
		data.resize((size_t(src->getLength())+2047) & ~size_t(2047));
		auto name = spec.substr(eq+1);
		auto path = std::filesystem::u8path(name);
		if (std::filesystem::is_regular_file(path)) {
			auto n = std::filesystem::file_size(path);
			if (n > src->getLength()) throw std::invalid_argument("Replacement exceeds ISO extent");
			std::ifstream input(path,std::ios::binary);
			input.exceptions(std::ios::badbit | std::ios::failbit);
			input.read(reinterpret_cast<char *>(data.data()),n);
		} else {
			auto dst = lookup(iso,name);
			if (dst->getLength() > src->getLength()) throw std::invalid_argument("Replacement exceeds ISO extent");
			static_cast<IsoFs::File *>(dst.get())->read(data.data(),dst->getLength());
		}
	}
};
}
