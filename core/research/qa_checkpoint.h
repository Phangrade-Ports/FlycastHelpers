#pragma once
#include "qa_state_file.h"
#include "qa_export_images.h"
#include "hw/sh4/sh4_interpreter.h"
#include "rend/dx11/dx11_renderer.h"

namespace qa {
// Native Flycast readers ignore data following the serialized machine.
// The QA suffix preserves the timeline and interpreter instruction pairing.
struct CheckpointInfo {
	char magic[8];
	u32 base, issue, addresses[2];
};

// Native TA state contains the parameter bytes but loses submission-time
// ownership and XMTRX. Save only the observed values, never host pointers.
struct BlockInfo {
	u64 generation, tick, contextGeneration;
	u32 pc, pr, flags, renderPass;
	u16 opcode, delaySlotDepth;
	u32 sourceAddress, taAddress, source;
	std::array<float,16> matrix;
};

inline void savePendingBlocks(std::vector<u8>& extra)
{
	auto append = [&](const auto& item) {
		auto p = reinterpret_cast<const u8 *>(&item);
		extra.insert(extra.end(),p,p+sizeof item);
	};
	for (auto *ctx : pendingContexts()) {
		const auto& blocks = ctx->researchBlockProvenance;
		const auto& tad = ctx == ta_ctx ? ta_tad : ctx->tad;
		if (blocks.empty() || blocks.size()*32 != size_t(tad.thd_data-tad.thd_root)) continue;
		append(ctx->Address);
		append(u32(blocks.size()));
		for (auto& b : blocks) {
			auto& token = b.initiator;
			u32 flags = u32(token.valid) | (u32(b.hasXmtrx)<<1) | (u32(b.available)<<2);
			append(BlockInfo{token.generation,token.tick,b.contextGeneration,token.pc,token.pr,flags,b.renderPass,
					token.opcode,token.delaySlotDepth,b.sourceAddress,b.taAddress,u32(b.source),b.xmtrx});
		}
	}
}

inline void restorePendingBlocks(const std::vector<u8>& extra)
{
	size_t pos = sizeof(CheckpointInfo);
	auto take = [&](auto& item) {
		check(sizeof item <= extra.size()-pos,"Truncated checkpoint provenance");
		memcpy(&item,extra.data()+pos,sizeof item);
		pos += sizeof item;
	};
	while (pos < extra.size()) {
		u32 addr, count;
		take(addr);
		take(count);
		auto& contexts = pendingContexts();
		auto it = std::find_if(contexts.begin(),contexts.end(),[&](auto *c){ return c->Address == addr; });
		check(it != contexts.end() && count <= TA_DATA_SIZE/32 && count <= (extra.size()-pos)/sizeof(BlockInfo)
				&& (*it)->getTADataEnd()-(*it)->getTADataBegin() == count*32,"Mismatched checkpoint TA context");
		auto& blocks = (*it)->researchBlockProvenance;
		blocks.resize(count);
		for (u32 i = 0; i < count; ++i) {
			BlockInfo b;
			take(b);
			auto& block = blocks[i];
			block.available = (b.flags & 4) != 0;
			block.contextGeneration = b.contextGeneration;
			block.source = research::PvrTaInputSource(b.source);
			block.sourceAddress = b.sourceAddress;
			block.taAddress = b.taAddress;
			block.renderPass = b.renderPass;
			block.initiator.generation = b.generation;
			block.initiator.tick = b.tick;
			block.initiator.pr = b.pr;
			block.initiator.opcode = b.opcode;
			block.initiator.delaySlotDepth = b.delaySlotDepth;
			block.contextAddress = addr;
			block.contextBlockOrdinal = i;
			block.initiator.valid = (b.flags & 1) != 0;
			block.initiator.pc = b.pc;
			block.hasXmtrx = (b.flags & 2) != 0;
			block.xmtrx = b.matrix;
		}
	}
}

inline void saveCheckpoint(const std::string& path, u32 base)
{
	int w = 0, h = 0;
	std::vector<u8> png, rgb;
	if (renderer->GetLastFrame(rgb,w,h)) {
		stbi_flip_vertically_on_write(0);
		check(stbi_write_png_to_func([](void *p, void *buf, int n) {
			auto& out = *static_cast<std::vector<u8> *>(p);
			auto *src = static_cast<u8 *>(buf);
			out.insert(out.end(),src,src+n);
		},&png,w,h,3,rgb.data(),0) != 0,"Checkpoint PNG failed");
	}
	auto *cpu = static_cast<Sh4Interpreter *>(emu.getSh4Executor());
	CheckpointInfo info{{'Q','A','F','L','Y','0','0','1'},base,cpu->issueState(),{}};
	framebufferHistory(info.addresses,false);
	std::vector<u8> extra(sizeof info);
	memcpy(extra.data(),&info,sizeof info);
	savePendingBlocks(extra);
	check(dc_saveStateFile(0,png.data(),u32(png.size()),path,extra),"Cannot write Flycast state");
}

inline u32 loadCheckpoint(const std::string& path)
{
	std::vector<u8> png, extra;
	check(dc_loadStateFile(0,path,&png,&extra),"Cannot load Flycast state");
	static_cast<DX11Renderer *>(renderer)->restoreQaFrame(png);
	CheckpointInfo info{};
	if (extra.size() >= sizeof info && !memcmp(extra.data(),"QAFLY001",8)) {
		memcpy(&info,extra.data(),sizeof info);
		framebufferHistory(info.addresses,true);
		restorePendingBlocks(extra);
		static_cast<Sh4Interpreter *>(emu.getSh4Executor())->restoreIssueState(info.issue);
	}
	return info.base;
}
}
