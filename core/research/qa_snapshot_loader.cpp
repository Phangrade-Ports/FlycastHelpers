#include "qa_snapshot_loader.h"
#include "hw/aica/aica_if.h"
#include "hw/aica/aica_mem.h"
#include "hw/aica/sgc_if.h"
#include "hw/pvr/Renderer_if.h"
#include "hw/pvr/pvr_mem.h"
#include "rend/TexCache.h"
#include "rend/texconv.h"
#include "qa_snapshot_container.h"
#include <sstream>

namespace qa {
namespace {
SnapshotFile snapshot;

// DCTA v2 stores the modeled PVR registers, then one descriptor and
// five lists of original 32-byte TA parameters per region pass.
struct Registers {
	u16 fog[128];
	u32 dirty, color, density;
	float xyz[3][3];
	u32 argb[3], clip[4], opensFrame, stride;
	s32 shadow;
	u32 vertexColor, clampMin, clampMax;
};
struct Stream {
	char magic[4];
	u32 version, frame, count;
	Registers regs;
	u32 paletteFormat, palette[1024];
};
static_assert(sizeof(Stream) == 4472 && offsetof(Registers,vertexColor) == 344);

struct Pass {
	RenderPass flags{};
	const u8 *lists[5]{};
	u32 sizes[5]{};
};
struct Submission {
	Stream stream{};
	std::vector<Pass> passes;
};
std::vector<std::vector<Submission>> frames;
u64 generation;
constexpr size_t mmioSize = 0x10000;

void restoreVideo(unsigned index)
{
	// MMIO starts at 0x005f0000, with the PVR at 0x005f8000. Restore only
	// display state, without triggering guest register writes or rescheduling sync.
	const auto& mmio = snapshot.get("MMIO",index,true);
	auto read = [&](u32 offset, u32 fallback) {
		u32 value = fallback;
		if (!mmio.empty())
			memcpy(&value,mmio.data()+0x8000+offset,sizeof value);
		return value;
	};

	// Legacy GPU0 contains no timing. Use 640x480 progressive RGB565 so
	// getPvrFramebufferSize doesn't cap the source at the reset mode's 240 lines.
	FB_R_CTRL.full = read(FB_R_CTRL_addr,0x00800005);
	FB_R_SIZE.full = read(FB_R_SIZE_addr,(1u << 20) | (479u << 10) | 319u);
	FB_R_SOF1 = read(FB_R_SOF1_addr,0);
	FB_R_SOF2 = read(FB_R_SOF2_addr,0);
	FB_W_CTRL.full = read(FB_W_CTRL_addr,0);
	FB_W_SOF1 = read(FB_W_SOF1_addr,0);
	FB_W_SOF2 = read(FB_W_SOF2_addr,0);
	FB_W_LINESTRIDE.full = read(FB_W_LINESTRIDE_addr,160);
	SPG_CONTROL.full = read(SPG_CONTROL_addr,0);
	SPG_LOAD.full = read(SPG_LOAD_addr,(524u << 16) | 857u);
	VO_CONTROL.full = read(VO_CONTROL_addr,0x108);
	VO_STARTX.full = read(VO_STARTX_addr,0xa8);
	VO_STARTY.full = read(VO_STARTY_addr,0x00280028);
	SCALER_CTL.full = read(SCALER_CTL_addr,1024);
}

void parseFrame(unsigned index)
{
	auto& bytes = snapshot.get("FIFO",index);
	size_t pos = 0;
	auto take = [&](size_t n) {
		check(n <= bytes.size()-pos,"Truncated DCTA");
		pos += n;
		return bytes.data()+pos-n;
	};
	while (pos < bytes.size()) {
		auto& sub = frames[index].emplace_back();
		auto& s = sub.stream;
		constexpr size_t prefix = offsetof(Stream,regs) + offsetof(Registers,vertexColor);
		memcpy(&s,take(prefix),prefix);
		check(!memcmp(s.magic,"DCTA",4) && (s.version == 1 || s.version == 2) && s.count <= 8,
				"Invalid DCTA header");
		if (s.version == 2)
			memcpy(&s.regs.vertexColor,take(12),12);
		else {
			s.regs.vertexColor = s.regs.color;
			s.regs.clampMax = UINT32_MAX;
		}
		memcpy(&s.paletteFormat,take(4100),4100);
		const auto *clip = s.regs.clip;
		check(s.paletteFormat < 4 && clip[0] <= clip[2] && clip[1] <= clip[3]
				&& clip[2] < 640 && clip[3] < 480,"Invalid DCTA palette or clip");
		sub.passes.resize(s.count);
		for (auto& p : sub.passes) {
			u32 desc[7];
			memcpy(desc,take(sizeof desc),sizeof desc);
			p.flags.autosort = desc[0] != 0;
			p.flags.z_clear = desc[1] != 0;
			size_t total = 0;
			for (unsigned i = 0; i < 5; ++i) {
				auto length = desc[i+2];
				total += length + 32;
				check(!(length % 32) && total <= TA_DATA_SIZE,"Invalid DCTA list size");
				p.sizes[i] = length;
				p.lists[i] = take(length);
			}
		}
	}
}

void registers(const Registers& r)
{
	FOG_COL_RAM.full = r.color;
	FOG_COL_VERT.full = r.vertexColor;
	FOG_DENSITY.full = r.density;
	FOG_CLAMP_MIN.full = r.clampMin;
	FOG_CLAMP_MAX.full = r.clampMax;
	for (unsigned i = 0; i < 128; ++i) FOG_TABLE[i] = r.fog[i];
	rend_updateFogTable();
	TEXT_CONTROL = (r.stride / 32) & 31;
	FPU_SHAD_SCALE.full = r.shadow < 0 ? 0 : 0x100 | (r.shadow & 255);
}

void submit(const Submission& sub)
{
	if (sub.passes.empty()) return; // held display
	auto& s = sub.stream;
	auto& r = s.regs;
	registers(r);
	pvr_WriteReg(PAL_RAM_CTRL_addr,s.paletteFormat);
	for (unsigned i = 0; i < 1024; ++i)
		pvr_WriteReg(PALETTE_RAM_START_addr+4*i,s.palette[i]);
	palette_update();

	// Same linked TA contexts consumed by STARTRENDER. DCTA has no guest
	// region array or object pointers, so provide the region flags directly.
	std::vector<std::unique_ptr<TA_context>> contexts;
	for (auto& pass : sub.passes) {
		auto ctx = std::make_unique<TA_context>();
		ctx->Alloc();
		ctx->Address = 0;
		ctx->replayPass = &pass.flags;
		if (!contexts.empty()) contexts.back()->nextContext = ctx.get();
		for (unsigned i = 0; i < 5; ++i) {
			auto n = pass.sizes[i];
			if (!n) continue;
			memcpy(ctx->tad.thd_data,pass.lists[i],n);
			ctx->tad.thd_data += n;
			// SDK ranges may exclude the zero End Of List parameter.
			if (pass.lists[i][n-29] & 0xe0) {
				memset(ctx->tad.thd_data,0,32);
				ctx->tad.thd_data += 32;
			}
		}
		contexts.push_back(std::move(ctx));
	}

	auto& ctx = *contexts.front();
	auto& rc = ctx.rend;
	rc.researchRenderGeneration = ++generation;
	rc.isRTT = false;
	rc.clearFramebuffer = r.opensFrame != 0;
	rc.framebufferWidth = 640;
	rc.framebufferHeight = 480;
	rc.globClip = {640,480};
	rc.fbClip.origin = {r.clip[0],r.clip[1]};
	rc.fbClip.size = {r.clip[2]-r.clip[0]+1,r.clip[3]-r.clip[1]+1};
	rc.fb_W_CTRL = FB_W_CTRL;
	rc.fb_W_SOF1 = FB_W_SOF1;
	rc.fb_W_LINESTRIDE = FB_W_LINESTRIDE.stride;
	rc.scaler_ctl = SCALER_CTL;
	// A zero scale means no scaling for sizing, but would collapse the scissor.
	if (!rc.scaler_ctl.vscalefactor)
		rc.scaler_ctl.vscalefactor = 1024;
	rc.fog_clamp_min = FOG_CLAMP_MIN;
	rc.fog_clamp_max = FOG_CLAMP_MAX;
	auto& bg = rc.global_param_op.front();
	bg.count = 4;
	bg.isp.DepthMode = 7;
	bg.pcw.Gouraud = 1;
	bg.tsp.FogCtrl = 2;
	for (unsigned i = 0; i < 3; ++i) {
		auto& v = rc.verts[i];
		v.x = r.xyz[i][0];
		v.y = r.xyz[i][1];
		v.z = std::max(r.xyz[i][2],1e-11f);
		memcpy(v.col,&r.argb[i],4);
	}
	// DCTA may store any three corners of the background rectangle. Put
	// the diagonal at strip indices 1 and 2, keeping each vertex's Z/color.
	auto *v = rc.verts.data();
	if (v[0].x != v[1].x && v[0].y != v[1].y)
		std::swap(v[0], v[2]);
	else if (v[0].x != v[2].x && v[0].y != v[2].y)
		std::swap(v[0], v[1]);
	v[3] = v[2];
	v[3].x = v[1].x + v[2].x - v[0].x;
	v[3].y = v[1].y + v[2].y - v[0].y;
	++FrameCount;
	renderer->Process(&ctx);
	check(renderer->Render(),"DCTA render failed");
}
}

void loadSnapshot(Options& opt, Replay& replay, uint32_t& base)
{
	snapshot.read(opt.snapshot);
	auto& h = snapshot.header;
	check(h.rtc <= UINT32_MAX-631152000u && opt.stop <= h.span,"Invalid RTC or step count for snapshot");
	base = h.base;
	opt.seed = u32(h.rtc);
	if (!opt.stop) {
		opt.stop = h.span;
		if (!opt.capture.every && opt.capture.spans.empty()) opt.capture.spans.emplace_back(opt.stop,opt.stop);
		if (opt.has("passes") && !opt.explicitPasses) opt.passes = opt.capture;
	}
	// GPU packs do not include a runnable CPU or main RAM.
	opt.kinds.erase("cpu");
	opt.kinds.erase("ram4k");
	frames.resize(h.span);
	for (unsigned i = 0; i < h.span; ++i) {
		check(snapshot.get("VRAM",i).size() == 8388608 && snapshot.get("ARAM",i).size() == 2097152
				&& snapshot.get("GPU0",i).size() == sizeof(Registers),"Wrong Dreamcast GPU pack region size");
		auto n = snapshot.get("AUD0",i,true).size();
		check(!n || n == 32768 || n == 32768+64*36,"Wrong AICA register chunk size");
		const auto& mmio = snapshot.get("MMIO",i,true);
		check(mmio.empty() || mmio.size() == mmioSize,"Wrong Dreamcast MMIO chunk size");
		parseFrame(i);
	}
	auto& pads = snapshot.get("PADS",0,true);
	if (opt.input.empty() && !pads.empty()) {
		std::istringstream in(std::string(pads.begin(),pads.end()));
		replay.load(in,pads.size());
	}
}

void prepareSnapshotFrame(unsigned index)
{
	restoreVideo(index);
	auto& video = snapshot.get("VRAM",index);
	for (unsigned i = 0; i < video.size(); i += 4096)
		VramLockedWriteOffset(i);
	memcpy(&vram[0],video.data(),video.size());
	Registers r;
	memcpy(&r,snapshot.get("GPU0",index).data(),sizeof r);
	registers(r);
	memcpy(&aica::aica_ram[0],snapshot.get("ARAM",index).data(),2097152);
	auto& audio = snapshot.get("AUD0",index,true);
	if (!audio.empty()) {
		memcpy(aica::aica_reg,audio.data(),32768);
		aica::sgc::restoreQaVoices(audio.size() > 32768 ? audio.data()+32768 : nullptr);
	}
}

void renderSnapshotFrame(unsigned index)
{
	if (index) prepareSnapshotFrame(index);
	for (const auto& submission : frames.at(index))
		submit(submission);
	for (int i = 0; i < 735; ++i)
		aica::timeStep();
}
}
