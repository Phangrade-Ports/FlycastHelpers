#include "qa_export_runtime.h"
#include "qa_export_cli.h"
#include "cfg/cfg.h"
#include "cfg/option.h"
#include "emulator.h"
#include "hw/aica/dsp.h"
#include "hw/maple/maple_cfg.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/pvr_regs.h"
#include "hw/sh4/sh4_mem.h"
#include "hw/sh4/sh4_sched.h"
#include "reios/reios.h"
#include "research/aica_observation.h"
#include "qa_export_cpu.h"
#include "version.h"
#include "wsi/context.h"
#include "qa_export_overrides.h"
#include "research_control.h"
#include <atomic>
#include <thread>
#include <stb_image_write.h>
#include <bitset>
#include <chrono>
#include <memory>

#include "qa_export_images.h"
#include "qa_snapshot_loader.h"
#include "qa_export_audio.h"

#include "qa_checkpoint.h"

namespace qa {
namespace fs = std::filesystem;
namespace {
Options opt;
Replay replay;
std::vector<Poke> pokes;
std::vector<Overlay> redirects;
std::atomic<bool> exitRequested{false};
uint32_t vb, drawNumber, firstDigest, lastDigest;
uint64_t samples, fold;
AudioWindow audio;
PassDump passes;
uint32_t stepTarget, forceCapture, baseVblank;
bool pendingSave;
std::array<uint64_t,4096> pages;
std::vector<uint32_t> captures;
std::vector<int16_t> pcm;
std::ofstream draws, digests;
using File = std::unique_ptr<FILE,decltype(&fclose)>;
File wav(nullptr,fclose), ram(nullptr,fclose), geom(nullptr,fclose);
bool done;
std::exception_ptr error;

void open(File& f, const char *name)
{
	f.reset(_wfopen((opt.dir / name).c_str(), L"wb"));
	check(bool(f), name);
}

void output(std::ofstream& out, const fs::path& path)
{
	out.exceptions(std::ios::badbit | std::ios::failbit);
	out.open(path, std::ios::binary);
}

void meta(bool complete, uint64_t drops)
{
	json doc = {{"schema",QA_EXPORT_SCHEMA},{"complete",complete},{"dropped_events",drops},
		{"helper_name","FlycastHelpers"},{"helper_git_sha",GIT_HASH},{"console","dreamcast_sh4"},
		{"cpu_backend","interpreter"},{"gpu_backend",opt.snapshot.empty() ? "d3d11_warp_hidden" : "d3d11_oit_hidden"},
		{"media",{{"path",settings.content.path},{"vfs_redirects",opt.vfs},{"game_id",settings.content.gameId},{"title",settings.content.title},
			{"disc_header_sha256",research::sha256ToHex(research::sha256(&ip_meta,sizeof ip_meta))}}},
		{"determinism",{{"rtc_seed",opt.seed},{"threaded_rendering",false},{"guest_clocked_audio",true}}},
		{"clocks",{{"cpu_hz",200000000},{"vblank_hz",59.94005994},{"audio_sample_rate_hz",44100},
			{"nominal_samples_per_vblank",735.735}}},
		{"memory_regions",json::array({{{"region_id",0},{"name","main_ram"},{"guest_phys_base","0x0c000000"},
			{"guest_virt_base","0x8c000000"},{"size_bytes",16777216},{"page_size_bytes",4096},
			{"page_count",4096},{"ram_byte_order","little"}}})},
		{"snapshot_base_vblank",baseVblank},{"snapshot_tier",opt.snapshot.empty() ? 0 : 2},{"input_offset_vblank",opt.offset},
		{"exports_enabled",opt.kinds},{"ram_pokes",opt.pokes},{"vblanks_simulated",vb},{"vblanks_digested",{firstDigest,lastDigest}},
		{"vblanks_captured",captures},{"audio_total_frames",samples}};
	if (complete && !opt.snapshot.empty()) {
		doc["gpu_adapter"] = GraphicsContext::Instance()->getDriverName();
		doc["oit"] = {{"layers",config::PerPixelLayers.get()},{"buffer_bytes",config::PixelBufferSize.get()},
			{"modifier_volumes",config::ModifierVolumes.get()}};
	}
	std::ofstream out;
	output(out,opt.dir / "meta.json");
	out << doc.dump(2,' ',false,json::error_handler_t::replace) << '\n';
	out.close();
}

json ramRecord()
{
	bool baseline = !firstDigest || vb % 600 == 0;
	std::vector<QaRamDelta> delta;
	for (uint32_t i = 0; i < pages.size(); ++i) {
		uint64_t h = qa_fnv1a64(&mem_b[i * QA_PAGE_BYTES],QA_PAGE_BYTES);
		if (h == pages[i]) continue;
		fold ^= qa_page_fold(pages[i] ^ h,i);
		pages[i] = h;
		if (!baseline) delta.push_back({i,h});
	}
	auto pos = _ftelli64(ram.get());
	QaRamPacket h{vb,0,uint16_t(!baseline),uint32_t(baseline ? pages.size() : delta.size()),0};
	const void *data = baseline ? static_cast<const void *>(pages.data()) : delta.data();
	check(pos >= 0 && qa_ram_write(ram.get(),h,data), "RAM write failed");
	return {{"region_id",0},{"dirty_pages",h.entry_count},{"xor_fold_digest",hex(fold)},
		{"bin_offset",pos},{"bin_bytes",_ftelli64(ram.get()) - pos}};
}

fs::path passDir(unsigned frame)
{
	return opt.dir / "passes" / numbered("frame_",frame);
}

bool capturing(unsigned frame)
{
	return opt.capture.contains(frame) || opt.passes.contains(frame) || frame == forceCapture;
}

void record()
{
	++vb;
	for (const auto& poke : pokes) poke.apply(vb);
	const bool capture = capturing(vb);
	if (opt.passes.contains(vb)) passes.finish(passDir(vb),vb);
	pendingSave = opt.saves.contains(vb);
	if (capture) {
		captures.push_back(vb);
		if (opt.has("frames") || vb == forceCapture) screenshot(opt.dir,vb);
		if (draws.is_open())
			draws << json{{"vblank",vb},{"n",drawNumber},{"pass_id",0},{"k","present"}}.dump() << '\n';
	}
	drawNumber = 0;
	if (wav) {
		check(pcm.empty() || fwrite(pcm.data(),2,pcm.size(),wav.get()) == pcm.size(),"PCM write failed");
		samples += pcm.size()/2;
	}
	if (digests.is_open() && (opt.digest.contains(vb) || (wav && capture))) {
		const auto& p = replay.state[0].pad;
		json row = {{"vblank",vb},{"emu_tick",sh4_sched_now64()},
			{"pad0",{{"buttons",hex(p.buttons,4)},{"lt",p.left},{"rt",p.right},{"lx",p.x},{"ly",p.y}}}};
		if (opt.has("cpu")) cpuRecord(row, vb == 1 || capture || (opt.regsEvery && vb % opt.regsEvery == 0));
		if (ram) row["ram4k"] = ramRecord();
		if (wav) row["audio"] = audio.record(pcm,samples,capture);
		digests << row.dump() << '\n';
		if (!firstDigest) firstDigest = vb;
		lastDigest = vb;
	}
	pcm.clear();
	audio = {};
	replay.advance(uint64_t(vb)+opt.offset+(!opt.snapshot.empty() && opt.input.empty()));
	done = vb == opt.stop;
}
} // namespace

bool headless() { return opt.enabled; }
void requestExit() { exitRequested = true; }

void redirect(unsigned fad, unsigned char *sector)
{
	for (auto& r : redirects) {
		uint64_t pos = uint64_t(fad - r.start) * 2048;
		if (pos < r.data.size()) memcpy(sector,r.data.data() + pos,2048);
	}
}

bool getPad(unsigned player, PlainJoystickState& pad)
{
	pad = PlainJoystickState{};
	if (player >= replay.state.size()) return true;
	const auto& s = replay.state[player];
	if (player && !s.connected) return true;
	pad.kcode = ~s.pad.buttons;
	pad.joy[PJAI_X1] = s.pad.x + 128;
	pad.joy[PJAI_Y1] = s.pad.y + 128;
	pad.joy[PJAI_X2] = s.rx + 128;
	pad.joy[PJAI_Y2] = s.ry + 128;
	pad.trigger[PJTI_L] = s.pad.left;
	pad.trigger[PJTI_R] = s.pad.right;
	return true;
}

void configure(int& argc, char **argv)
{
	opt.parse(argc,argv);
	if (!headless()) return;
	if (!opt.snapshot.empty()) loadSnapshot(opt,replay,baseVblank);
	fs::create_directories(opt.dir);
	meta(false,0);
	if (!opt.input.empty()) replay.load(opt.input);
	replay.advance(uint64_t(opt.offset)+(!opt.snapshot.empty() && opt.input.empty()));
	for (auto& p : opt.pokes) pokes.emplace_back(p);
	if (!opt.control.empty()) {
		for (int player = 2; player <= 4; ++player)
			config::setTransient("input","device" + std::to_string(player),"0");
		const std::string prefix = "tcp:127.0.0.1:";
		auto comma = opt.control.find(",token=");
		check(opt.control.rfind(prefix,0) == 0,"Expected loopback QA control address");
		auto port = number(opt.control.substr(prefix.size(),comma-prefix.size()));
		check(port && port <= 65535,"Invalid control port");
		config::setTransient("research","ControlPort",std::to_string(port));
		if (comma != std::string::npos) config::setTransient("research","ControlToken",opt.control.substr(comma+7));
	}
	auto state = opt.dir / (".state-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
	check(fs::create_directory(state),"Cannot isolate QA save data");
	set_user_config_dir(state.u8string() + "/");
	set_user_data_dir(state.u8string() + "/");
	config::setTransient("audio","backend","null");
	config::setTransient("research","DreamcastRtcSeed",std::to_string(opt.seed + 631152000u));
	for (auto key : {"rend.ThreadedRendering","Dynarec.Enabled","rend.vsync","FetchBoxart"})
		config::setTransient("config",key,"no");
	config::setTransient("config","aica.DSPEnabled","yes");
	const auto backend = opt.snapshot.empty() ? RenderType::DirectX11 : RenderType::DirectX11_OIT;
	config::setTransient("config","pvr.rend",std::to_string(int(backend)));
	if (!opt.snapshot.empty()) {
		// Replay the captured TA lists at native resolution. The OIT shader
		// supports 256 layers, requiring 1200 MiB at 640x480 (16 bytes/node).
		for (auto key : {"rend.ModifierVolumes","rend.UseMipmaps","rend.Fog","rend.NativeDepthInterpolation"})
			config::setTransient("config",key,"yes");
		for (auto key : {"ta.skip","pvr.AutoSkipFrame","rend.TextureFiltering","rend.PerStripSorting"})
			config::setTransient("config",key,"0");
		config::setTransient("config","rend.Resolution","480");
		config::setTransient("config","rend.PixelBufferSize",std::to_string(2_GB));
	}
	for (auto& p : replay.others)
		if (p.player && p.player < 4 && p.connected)
			config::setTransient("input","device" + std::to_string(p.player+1),"0");
}

bool vblank()
{
	try {
		if (!done && !error) record();
	} catch (...) {
		error = std::current_exception();
	}
	return done || bool(error) || pendingSave || (stepTarget && vb == stepTarget);
}

bool dumpingPasses()
{
	return headless() && !done && !error && opt.passes.contains(vb+1);
}

unsigned channelFrame(const char *list)
{
	return !opt.channelLists.empty() && dumpingPasses() && opt.channelLists.count(list) ? vb+1 : 0;
}

void channelImage(const char *list, const char *channel, unsigned w, unsigned h, const std::vector<u8>& rgb)
{
	try {
		auto dir = opt.channelDir;
		const auto& spans = opt.passes.spans;
		if (opt.passes.every || spans.size() != 1 || spans.front().first != spans.front().second)
			dir /= numbered("frame_",vb+1);
		fs::create_directories(dir);
		writeChannelPng(dir / (std::string("pass_") + list + "_" + channel + ".png"),w,h,rgb);
	} catch (...) { error = std::current_exception(); }
}

void passImage(const char *list, unsigned pass, unsigned draws, unsigned addr, bool rtt,
		unsigned w, unsigned h, std::vector<unsigned char> rgb)
{
	try {
		passes.add(passDir(vb+1),list,pass,draws,addr,rtt,w,h,std::move(rgb));
	} catch (...) { error = std::current_exception(); }
}

void stateFile(const std::string& path, bool save)
{
	check(opt.snapshot.empty(),"GPU replay does not contain a machine state");
	check(!emu.running() && !path.empty(),"Expected a paused emulator and state path");
	if (save) saveCheckpoint(path,baseVblank+vb);
	else {
		const u32 loadedBase = loadCheckpoint(path);
		if (!vb) baseVblank = loadedBase;
		pcm.clear();
		audio = {};
	}
}

void setPad(unsigned player, unsigned buttons, int x, int y, unsigned lt, unsigned rt)
{
	auto& p = replay.state.at(player);
	p.connected = 1;
	p.pad.buttons = buttons;
	p.pad.x = int8_t(x);
	p.pad.y = int8_t(y);
	p.pad.left = uint8_t(lt);
	p.pad.right = uint8_t(rt);
}

unsigned captureNow()
{
	check(!emu.running(),"Pause before capturing");
	screenshot(opt.dir,vb);
	json row = {{"vblank",vb},{"channels",channels(0)}};
	if (opt.snapshot.empty()) {
		row["ram_digest"] = hex(qa_fnv1a64(&mem_b[0],RAM_SIZE));
		cpuRecord(row,true);
		std::ofstream memory;
		output(memory,opt.dir / numbered("ram_",vb,".bin"));
		memory.write(reinterpret_cast<const char *>(&mem_b[0]),RAM_SIZE);
		memory.close();
	}
	std::ofstream out;
	output(out,opt.dir / numbered("capture_",vb,".json"));
	out << row.dump() << '\n';
	out.close();
	if (captures.empty() || captures.back() != vb) captures.push_back(vb);
	return vb;
}

static void advance()
{
	if (opt.snapshot.empty()) emu.render();
	else {
		renderSnapshotFrame(vb);
		vblank();
	}
	// Serialize only after the SH-4 scheduler has returned from the vblank callback.
	if (pendingSave && !error) {
		pendingSave = false;
		fs::create_directories(opt.dir / "states");
		auto path = opt.dir / "states" / numbered("vblank_",vb,".state");
		saveCheckpoint(path.u8string(),baseVblank+vb);
	}
}

unsigned step(unsigned count, bool capture)
{
	check(!emu.running() && count && count <= UINT32_MAX-vb && (!opt.stop || count <= opt.stop-vb),
			"Step requires a paused emulator and a count within the run");
	stepTarget = vb + count;
	forceCapture = capture ? stepTarget : 0;
	emu.start();
	while (vb < stepTarget && emu.running() && !error && !exitRequested)
		advance();
	emu.stop();
	const auto target = stepTarget;
	stepTarget = forceCapture = 0;
	if (error) std::rethrow_exception(error);
	check(vb == target,"Incomplete step");
	return vb;
}

int run()
{
	check(!settings.content.path.empty(),"QA requires media");
	check(rend_init_renderer(),"Cannot initialize renderer");
	const auto disc = settings.content.path;
	emu.loadGame(disc.c_str());
	check(!settings.content.path.empty() && settings.platform.isConsole() && RAM_SIZE == 16777216,
		"Expected a Dreamcast disc");
	check(!config::ThreadedRendering && !config::DynarecEnabled && config::AudioBackend.get() == "null",
		"Conflicting QA configuration");
	if (!opt.snapshot.empty()) {
		// Title profiles may impose smaller layer counts or route output
		// through guest VRAM. GPU packs export the resolved target directly.
		config::PerPixelLayers.override(256);
		config::EmulateFramebuffer.override(false);
		check(config::RendererType == RenderType::DirectX11_OIT && GraphicsContext::Instance()->hasPerPixel()
				&& config::ModifierVolumes && config::PixelBufferSize.get() == int64_t(2_GB),
				"GPU replay requires DX11 per-pixel sorting and modifier volumes");
	}
	if (!opt.loadState.empty()) stateFile(opt.loadState.u8string(),false);
	if (opt.has("cpu") || opt.has("ram4k") || opt.has("audio")) output(digests,opt.dir / "vblank_digests.jsonl");
	if (opt.has("ram4k")) { open(ram,"ram4k_pages.bin"); check(qa_ram_begin(ram.get(),1),"RAM header"); }
	if (opt.has("geom")) { open(geom,"bones_or_verts.bin"); check(qa_geom_begin(geom.get(),QA_DC),"Geometry header"); }
	research::AicaObservationSubscription aicaSub = 0;
	research::PvrDrawObservationSubscription drawSub = 0;
	if (opt.has("audio")) {
		open(wav,"audio.wav");
		check(qa_wav_header(wav.get(),44100,0),"WAV header");
		aicaSub = research::subscribeAicaObservations([](const auto& a) {
			if (!done) audio.observe(a,pcm);
		});
	}
	if (!opt.snapshot.empty()) prepareSnapshotFrame(0);
	if (opt.has("draws") || geom || opt.saves.every || !opt.saves.spans.empty()) {
		if (opt.has("draws") || geom) output(draws,opt.dir / "draws.jsonl");
		drawSub = research::subscribePvrDrawObservations([](const auto& d) {
			if (d.type != research::PvrDrawObservationType::PrimitiveDecoded || done || error
					|| !draws.is_open() || !capturing(vb+1)) return;
			try { draws << drawRow(d,vb+1,drawNumber++,geom.get()).dump() << '\n'; }
			catch (...) { error = std::current_exception(); }
		});
	}
	for (const auto& path : opt.vfs) redirects.emplace_back(path);
	if (!opt.paused || opt.steps) emu.start();
	while (!done && !error && !exitRequested) {
		research::pollResearchControl();
		if (emu.running() && !exitRequested && !done) advance();
		else if (config::ResearchControlPort.get()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
		else break;
	}
	emu.stop();
	research::unsubscribePvrDrawObservations(drawSub);
	research::unsubscribeAicaObservations(aicaSub);
	rend_term_renderer();
	if (error) std::rethrow_exception(error);
	check(done || exitRequested,"Emulation ended before stop vblank");
	if (wav) check(qa_wav_header(wav.get(),44100,samples),"WAV finalize");
	for (auto f : {&wav,&geom,&ram})
		if (*f) check(fclose(f->release()) == 0,"Binary close failed");
	if (draws.is_open()) draws.close();
	if (digests.is_open()) digests.close();
	auto drops = research::pvrDrawObservationDroppedCount() + research::aicaObservationDroppedCount();
	meta(!drops,drops);
	return drops ? 2 : 0;
}
} // namespace qa
