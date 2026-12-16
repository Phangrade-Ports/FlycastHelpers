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
#include "qa_export_draw.h"
#include "version.h"
#include "qa_export_overrides.h"
#include "research_control.h"
#include <atomic>
#include <thread>
#include <stb_image_write.h>
#include <bitset>
#include <chrono>
#include <memory>

namespace qa {
namespace fs = std::filesystem;
namespace {
Options opt;
Replay replay;
std::vector<Poke> pokes;
std::vector<Overlay> redirects;
std::atomic<bool> exitRequested{false};
uint32_t vb, drawNumber, firstDigest, lastDigest;
uint64_t samples, voiceMask, fold;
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
		{"cpu_backend","interpreter"},{"gpu_backend","d3d11_warp_hidden"},
		{"media",{{"path",settings.content.path},{"vfs_redirects",opt.vfs},{"game_id",settings.content.gameId},{"title",settings.content.title},
			{"disc_header_sha256",research::sha256ToHex(research::sha256(&ip_meta,sizeof ip_meta))}}},
		{"determinism",{{"rtc_seed",opt.seed},{"threaded_rendering",false},{"guest_clocked_audio",true}}},
		{"clocks",{{"cpu_hz",200000000},{"vblank_hz",59.94005994},{"audio_sample_rate_hz",44100},
			{"nominal_samples_per_vblank",735.735}}},
		{"memory_regions",json::array({{{"region_id",0},{"name","main_ram"},{"guest_phys_base","0x0c000000"},
			{"guest_virt_base","0x8c000000"},{"size_bytes",16777216},{"page_size_bytes",4096},
			{"page_count",4096},{"ram_byte_order","little"}}})},
		{"exports_enabled",opt.kinds},{"ram_pokes",opt.pokes},{"vblanks_simulated",vb},{"vblanks_digested",{firstDigest,lastDigest}},
		{"vblanks_captured",captures},{"audio_total_frames",samples}};
	std::ofstream out;
	output(out,opt.dir / "meta.json");
	out << doc.dump(2,' ',false,json::error_handler_t::replace) << '\n';
	out.close();
}

void cpuRecord(json& row, bool full)
{
	const auto& c = Sh4cntx;
	std::array<uint32_t,52> cpu{};
	std::copy_n(c.r,16,cpu.begin());
	std::copy_n(c.r_bank,8,cpu.begin()+16);
	uint32_t control[] = {c.pc,c.pr,c.gbr,c.vbr,c.ssr,c.spc,c.sgr,c.dbr,c.mac.h,c.mac.l,c.sr.getFull(),c.fpul};
	std::copy_n(control,12,cpu.begin()+24);
	memcpy(cpu.data()+36,c.sq_buffer,sizeof c.sq_buffer);
	std::array<uint32_t,33> fp;
	memcpy(fp.data(),c.fr,sizeof c.fr);
	memcpy(fp.data()+16,c.xf,sizeof c.xf);
	fp[32] = c.fpscr.full;
	row["pc"] = hex(c.pc,8);
	row["cpu_digest"] = hex(qa_fnv1a64(cpu.data(),sizeof cpu));
	row["fpu_simd_digest"] = hex(qa_fnv1a64(fp.data(),sizeof fp));
	json& regs = row["regs_full"];
	if (!full) return;
	auto bank = [&](const char *name, const uint32_t *values, size_t count) {
		for (size_t i = 0; i < count; ++i) regs[name].push_back(hex(values[i],8));
	};
	bank("r",cpu.data(),16);
	bank("r_bank",cpu.data()+16,8);
	bank("sq_bits",cpu.data()+36,16);
	bank("fr_bits",fp.data(),16);
	bank("xf_bits",fp.data()+16,16);
	const char *names[] = {"pc","pr","gbr","vbr","ssr","spc","sgr","dbr","mach","macl","sr","fpul"};
	for (size_t i = 0; i < std::size(names); ++i) regs[names[i]] = hex(control[i],8);
	regs["fpscr"] = hex(fp[32],8);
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

void screenshot()
{
	int w = 0, h = 0;
	std::vector<u8> rgb;
	check(renderer != nullptr, "Renderer unavailable");
	if (!renderer->GetLastFrame(rgb,w,h)) {
		// Before the first TA frame, use the guest scanout (including border blanking).
		FramebufferInfo info;
		info.update();
		renderer->RenderFramebuffer(info);
		check(renderer->GetLastFrame(rgb,w,h), "Framebuffer readback failed");
	}
	check(w > 0 && h > 0
		&& rgb.size() == size_t(w)*h*3, "No rendered frame at requested vblank");
	char path[64];
	snprintf(path,sizeof path,"vblank_%06u.png",vb);
	std::ofstream png;
	output(png,opt.dir / "frames" / path);
	stbi_flip_vertically_on_write(0);
	check(stbi_write_png_to_func([](void *p, void *buf, int size) {
		static_cast<std::ofstream *>(p)->write(static_cast<char *>(buf),size);
	},&png,w,h,3,rgb.data(),0) != 0,"PNG write failed");
	png.close();
}

void record()
{
	++vb;
	for (const auto& poke : pokes) poke.apply(vb);
	const bool capture = opt.capture.contains(vb);
	if (capture) {
		captures.push_back(vb);
		if (opt.has("frames")) screenshot();
		if (draws.is_open())
			draws << json{{"vblank",vb},{"n",drawNumber},{"pass_id",0},{"k","present"}}.dump() << '\n';
	}
	drawNumber = 0;
	if (wav) {
		check(pcm.empty() || fwrite(pcm.data(),2,pcm.size(),wav.get()) == pcm.size(),"PCM write failed");
		samples += pcm.size()/2;
	}
	if (digests.is_open() && opt.digest.contains(vb)) {
		const auto& p = replay.state[0].pad;
		json row = {{"vblank",vb},{"emu_tick",sh4_sched_now64()},
			{"pad0",{{"buttons",hex(p.buttons,4)},{"lt",p.left},{"rt",p.right},{"lx",p.x},{"ly",p.y}}}};
		if (opt.has("cpu")) cpuRecord(row, vb == 1 || capture || (opt.regsEvery && vb % opt.regsEvery == 0));
		if (ram) row["ram4k"] = ramRecord();
		if (wav) row["audio"] = {{"samples_this_vblank",pcm.size()/2},{"samples_total",samples},
			{"pcm_vblank_digest",hex(qa_fnv1a64(pcm.data(),pcm.size()*2))},
			{"active_voices",std::bitset<64>(voiceMask).count()},{"active_voice_mask_lo",hex(voiceMask)},
			{"dsp_active",config::DSPEnabled.get()},{"ring_or_dma_cursor",hex(aica::dsp::state.MDEC_CT,8)}};
		digests << row.dump() << '\n';
		if (!firstDigest) firstDigest = vb;
		lastDigest = vb;
	}
	pcm.clear();
	replay.advance(vb);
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
	fs::create_directories(opt.dir);
	meta(false,0);
	if (!opt.input.empty()) replay.load(opt.input);
	for (auto& p : opt.pokes) pokes.emplace_back(p);
	if (!opt.control.empty()) {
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
	config::setTransient("config","pvr.rend",std::to_string(int(RenderType::DirectX11)));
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
	return done || bool(error);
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
	if (opt.has("frames")) fs::create_directories(opt.dir / "frames");
	if (opt.has("cpu") || opt.has("ram4k") || opt.has("audio")) output(digests,opt.dir / "vblank_digests.jsonl");
	if (opt.has("ram4k")) { open(ram,"ram4k_pages.bin"); check(qa_ram_begin(ram.get(),1),"RAM header"); }
	if (opt.has("geom")) { open(geom,"bones_or_verts.bin"); check(qa_geom_begin(geom.get(),QA_DC),"Geometry header"); }
	research::AicaObservationSubscription aicaSub = 0;
	research::PvrDrawObservationSubscription drawSub = 0;
	if (opt.has("audio")) {
		open(wav,"audio.wav");
		check(qa_wav_header(wav.get(),44100,0),"WAV header");
		aicaSub = research::subscribeAicaObservations([](const auto& a) {
			if (a.type != research::AicaObservationType::SampleFrame || done) return;
			pcm.push_back(a.finalLeft);
			pcm.push_back(a.finalRight);
			voiceMask = a.activeChannelMask;
		});
	}
	if (opt.has("draws") || geom) {
		output(draws,opt.dir / "draws.jsonl");
		drawSub = research::subscribePvrDrawObservations([](const auto& d) {
			if (d.type != research::PvrDrawObservationType::PrimitiveDecoded || done || error
					|| !opt.capture.contains(vb+1)) return;
			try { draws << drawRow(d,vb+1,drawNumber++,geom.get()).dump() << '\n'; }
			catch (...) { error = std::current_exception(); }
		});
	}
	for (const auto& path : opt.vfs) redirects.emplace_back(path);
	if (!opt.paused) emu.start();
	while (!done && !error && !exitRequested) {
		research::pollResearchControl();
		if (emu.running()) emu.render();
		else if (config::ResearchControlPort.get()) std::this_thread::sleep_for(std::chrono::milliseconds(2));
		else break;
	}
	emu.stop();
	research::unsubscribePvrDrawObservations(drawSub);
	research::unsubscribeAicaObservations(aicaSub);
	rend_term_renderer();
	if (error) std::rethrow_exception(error);
	check(done || (!opt.stop && exitRequested),"Emulation ended before stop vblank");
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
