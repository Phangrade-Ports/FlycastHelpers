#pragma once
#include "qa_export_common.h"
#include <algorithm>
#include <array>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace qa {
inline uint32_t number(const std::string& s)
{
	uint32_t n;
	auto r = std::from_chars(s.data(), s.data() + s.size(), n);
	if (r.ec != std::errc() || r.ptr != s.data() + s.size())
		throw std::invalid_argument("Invalid QA number: " + s);
	return n;
}

struct Range {
	uint32_t every = 0;
	std::vector<std::pair<uint32_t, uint32_t>> spans;

	void parse(std::string s)
	{
		every = 0;
		spans.clear();
		if (s.rfind("every:", 0) == 0 && (every = number(s.substr(6))) != 0)
			return;
		for (;;) {
			auto comma = s.find(',');
			auto item = s.substr(0, comma);
			auto dash = item.find('-');
			auto first = number(item.substr(0, dash));
			auto last = dash == std::string::npos ? first : number(item.substr(dash + 1));
			if (!first || first > last)
				throw std::invalid_argument("Invalid QA range " + item);
			spans.emplace_back(first, last);
			if (comma == std::string::npos)
				break;
			s.erase(0, comma + 1);
		}
	}
	bool contains(uint32_t vb) const
	{
		if (every) return vb % every == 0;
		for (auto [lo, hi] : spans)
			if (vb >= lo && vb <= hi) return true;
		return false;
	}
};

struct Options {
	std::filesystem::path dir, input, loadState, snapshot;
	std::filesystem::path channelDir;
	std::set<std::string> channelLists;
	std::set<std::string> kinds;
	uint32_t stop = 0, seed = 946684800, regsEvery = 0;
	bool enabled = false, paused = false;
	std::string control;
	std::vector<std::string> vfs, pokes;
	Range capture, digest, saves, passes;
	uint32_t offset = 0, steps = 0;
	bool explicitPasses = false;

	bool has(const char *kind) const { return kinds.count(kind) != 0; }

	void parseChannels(std::string names)
	{
		const std::set<std::string> valid{"opaque","punch_through","translucent"};
		if (names == "all") {
			channelLists = valid;
			return;
		}
		for (;;) {
			auto comma = names.find(',');
			auto name = names.substr(0, comma);
			if (!valid.count(name)) throw std::invalid_argument("Unknown QA channel pass " + name);
			channelLists.insert(name);
			if (comma == std::string::npos) break;
			names.erase(0, comma + 1);
		}
	}

	void parse(int& argc, char **argv)
	{
		std::string streams = "minimal", captures = "stop";
		digest.every = 1;
		int next = 1;
		for (int i = 1; i < argc; ++i) {
			std::string key = argv[i];
			if (key.rfind("--qa-", 0) != 0) {
				argv[next++] = argv[i];
				continue;
			}
			enabled = true;
			if (key == "--qa-start-paused") { paused = true; continue; }
			if (key == "--qa-headless") {
				if (i + 1 < argc && (std::string(argv[i+1]) == "true" || std::string(argv[i+1]) == "1"))
					++i;
				continue;
			}
			if (++i >= argc) throw std::invalid_argument("Missing value for " + key);
			std::string v = argv[i];
			if (key == "--qa-export-dir") dir = std::filesystem::u8path(v);
			else if (key == "--qa-export") streams = v;
			else if (key == "--qa-vfs") vfs.push_back(v);
			else if (key == "--qa-poke") pokes.push_back(v);
			else if (key == "--qa-control") control = v;
			else if (key == "--qa-input") input = std::filesystem::u8path(v);
			else if (key == "--qa-input-offset-vblank") offset = number(v);
			else if (key == "--qa-load-state") loadState = std::filesystem::u8path(v);
			else if (key == "--qa-load-snapshot") snapshot = std::filesystem::u8path(v);
			else if (key == "--qa-save-state-vblanks") saves.parse(v);
			else if (key == "--qa-pass-dump-frame") { passes.parse(v); explicitPasses = true; }
			else if (key == "--qa-channel-dump") parseChannels(v);
			else if (key == "--qa-channel-dir") channelDir = std::filesystem::u8path(v);
			else if (key == "--qa-step-frames") {
				if (!(steps = number(v))) throw std::invalid_argument("Expected a positive frame count");
			}
			else if (key == "--qa-capture-vblanks") captures = v;
			else if (key == "--qa-vblanks") digest.parse(v);
			else if (key == "--qa-stop-vblank") stop = number(v);
			else if (key == "--qa-rtc-seed") seed = number(v);
			else if (key == "--qa-regs-every") regsEvery = number(v);
			else throw std::invalid_argument("Unsupported QA option " + key);
		}
		if (!enabled) return;
		argc = next;
		argv[next] = nullptr;
		if (!channelLists.empty()) {
			if (!explicitPasses || channelDir.empty())
				throw std::invalid_argument("--qa-channel-dump requires --qa-pass-dump-frame and --qa-channel-dir");
			channelDir = std::filesystem::absolute(channelDir);
			if (dir.empty()) dir = channelDir / "replay";
		}
		if (dir.empty() || seed > UINT32_MAX - 631152000u)
			throw std::invalid_argument("Expected --qa-export-dir and a representable RTC seed");
		if (!snapshot.empty() && (saves.every || !saves.spans.empty()))
			throw std::invalid_argument("A GPU pack cannot create machine checkpoints");
		if (!snapshot.empty() && !loadState.empty()) throw std::invalid_argument("Choose one QA state source");
		if (steps && stop && steps != stop) throw std::invalid_argument("Conflicting QA frame limits");
		if (steps) stop = steps;
		if (paused && control.empty() && !steps) throw std::invalid_argument("Paused QA needs --qa-control");
		if (captures != "stop") capture.parse(captures);
		else if (stop) capture.spans.emplace_back(stop, stop);
		if (streams == "minimal") streams = "meta,frames,audio";
		if (streams == "render") streams = "meta,frames,draws,geom";
		if (streams == "sim") streams = "meta,cpu,ram4k,audio";
		if (streams == "all") streams = "meta,frames,draws,geom,cpu,ram4k,audio";
		const std::set<std::string> valid{"meta","frames","draws","geom","cpu","ram4k","audio","passes"};
		for (;;) {
			auto comma = streams.find(',');
			auto kind = streams.substr(0, comma);
			if (!valid.count(kind)) throw std::invalid_argument("Unknown export kind " + kind);
			kinds.insert(kind);
			if (comma == std::string::npos) break;
			streams.erase(0, comma + 1);
		}
		kinds.insert("meta");
		if (explicitPasses) kinds.insert("passes");
		else if (has("passes")) passes = capture;
		dir = std::filesystem::absolute(dir);
	}
};

struct Replay {
	std::array<QaOtherPad,4> state{};
	std::vector<QaPad> pads;
	std::vector<QaOtherPad> others;
	size_t pad = 0, other = 0;

	void load(const std::filesystem::path& path)
	{
		std::ifstream in(path, std::ios::binary);
		load(in, std::filesystem::file_size(path));
	}

	void load(std::istream& in, uint64_t size)
	{
		in.exceptions(std::ios::failbit | std::ios::badbit);
		auto read = [&](void *p, size_t n) { if (n) in.read(static_cast<char *>(p), n); };
		auto word = [&]() { uint32_t n; read(&n, 4); return n; };
		char magic[8];
		read(magic, 8);
		if (memcmp(magic, "PORTREC1", 8)) throw std::invalid_argument("Invalid PORTREC1");
		auto section = [&](auto& dst, bool skip) {
			uint32_t n = word();
			if (n > (256u << 20) || uint64_t(in.tellg()) + n > size)
				throw std::invalid_argument("Truncated PORTREC1 section");
			if (skip) in.seekg(n, std::ios::cur);
			else {
				if (n % sizeof(dst[0])) throw std::invalid_argument("Partial PORTREC1 entry");
				dst.resize(n / sizeof(dst[0]));
				read(dst.data(), n);
			}
		};
		for (int i = 0; i < 5; ++i) section(pads, i != 1);
		auto reads = word(), end = word();
		if (uint64_t(in.tellg()) < size) section(others, false);
		while (uint64_t(in.tellg()) < size) section(pads, true);
		uint32_t vb = 0, index = 0;
		for (auto& p : pads) {
			if (p.vblank < vb || p.vblank > end || p.read_index < index || p.read_index >= reads)
				throw std::invalid_argument("Invalid PORTREC1 poll order");
			vb = p.vblank;
			index = p.read_index + 1;
		}
		vb = 0;
		for (auto& p : others) {
			if (p.pad.vblank < vb || p.pad.vblank > end || p.player >= 8)
				throw std::invalid_argument("Invalid PORTREC1 multiplayer timeline");
			vb = p.pad.vblank;
		}
		advance(0);
	}

	void advance(uint64_t vb)
	{
		while (pad < pads.size() && pads[pad].vblank <= vb) state[0].pad = pads[pad++];
		while (other < others.size() && others[other].pad.vblank <= vb) {
			const auto& p = others[other++];
			if (p.player == 0) { state[0].rx = p.rx; state[0].ry = p.ry; }
			else if (p.player < state.size()) state[p.player] = p;
		}
	}
};
}
