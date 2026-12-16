#pragma once
#include "qa_export_draw.h"
#include "hw/sh4/sh4_if.h"

namespace qa {
inline void cpuRecord(json& row, bool full)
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
}
