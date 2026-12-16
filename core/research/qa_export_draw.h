#pragma once
#include "qa_export_common.h"
#include "pvr_draw_observation.h"
#include "hw/pvr/ta_structs.h"
#include "json.hpp"
#include <cmath>
#include <glm/gtc/type_ptr.hpp>
#include "hw/pvr/pvr_regs.h"
#include <stdexcept>

namespace qa {
using json = nlohmann::json;
inline std::string hex(uint64_t value, int width = 16)
{
	char s[24];
	snprintf(s, sizeof s, "0x%0*llx", width, (unsigned long long)value);
	return s;
}

inline void check(bool ok, const char *what)
{
	if (!ok) throw std::runtime_error(what);
}

inline float asFloat(uint32_t bits)
{
	float f;
	memcpy(&f, &bits, sizeof f);
	return f;
}

inline uint32_t color(const std::array<uint8_t,4>& bytes)
{
	uint32_t value;
	memcpy(&value, bytes.data(), 4);
	return value;
}

inline json drawRow(const research::PvrDrawObservation& d, uint32_t vb, uint32_t n, FILE *geom)
{
	const bool triangles = d.primitiveKind == research::PvrPrimitiveKind::ModifierVolume;
	const bool translucent = d.listType == ListType_Translucent;
	const bool punch = d.listType == ListType_Punch_Through;
	ISP_TSP isp;
	isp.full = d.isp;
	TSP tsp;
	tsp.full = d.tsp;
	static const char *depth[] = {"never","less","equal","less_equal","greater","not_equal","greater_equal","always"};
	static const char *blend[] = {"zero","one","other_color","inv_other_color","src_alpha","inv_src_alpha","dst_alpha","inv_dst_alpha"};
	static const char *cull[] = {"none","none","back","front"};
	static const char *shading[] = {"decal","modulate","decal_alpha","modulate_alpha"};
	static const char *fogMode[] = {"table","vertex","disabled","table_alpha"};
	PCW pcw;
	pcw.full = d.pcw;
	TCW tcw;
	tcw.full = d.tcw;
	auto factor = [&](unsigned i, bool src, bool alpha) {
		if (i != 2 && i != 3) return std::string(blend[i]);
		return std::string(i == 3 ? "inv_" : "") + (src ? "dst_" : "src_") + (alpha ? "alpha" : "color");
	};
	const bool sorted = translucent && d.autosort;
	const auto *matrix = static_cast<const std::array<float,16> *>(nullptr);
	for (const auto *blocks : {&d.parameterBlocks, &d.vertexBlocks}) {
		for (const auto& block : *blocks)
			if (block.hasXmtrx) { matrix = &block.xmtrx; break; }
		if (matrix) break;
	}
	uint32_t state[] = {d.pcw, d.isp, d.tsp, d.tcw, d.tsp1, d.tcw1};
	json owner = nullptr;
	for (const auto& b : d.parameterBlocks)
		if (b.initiator.valid) { owner = hex(b.initiator.pc, 8); break; }
	json scissor = {0,0,d.targetWidth,d.targetHeight}, clipRect = nullptr;
	auto c = d.tileClip;
	if ((c >> 28) >= 2) {
		int x = c & 63, y = (c >> 12) & 31;
		clipRect = {x*32, y*32, (int((c >> 6) & 63)+1-x)*32, (int((c >> 17) & 31)+1-y)*32};
		if ((c >> 28) == 2) scissor = clipRect;
	}
	json textures = json::array();
	const auto& t = d.sampledTexture;
	if (t.available) {
		auto wrap = [](bool clamp, bool flip) { return clamp ? "clamp" : flip ? "mirror" : "repeat"; };
		textures.push_back({{"slot",0},{"guest_addr",hex(t.sourceAddress,8)},{"w",t.width},{"h",t.height},
			{"fmt","pvr_" + std::to_string(t.pixelFormat)},{"mips",(d.tcw >> 31) ? 4 + std::max(tsp.TexU+0,tsp.TexV+0) : 1},
			{"wrap",{wrap(tsp.ClampU,tsp.FlipU),wrap(tsp.ClampV,tsp.FlipV)}},
			{"filter",tsp.FilterMode ? "bilinear" : "nearest"},{"sha256",research::sha256ToHex(t.sourceDigest)},
			{"palette_sha256",research::sha256ToHex(t.paletteDigest)}});
	}
	std::vector<QaPostVertex> vertices;
	unsigned invalid = 0, total = 0, zero = 0, sliver = 0;
	double area = 0;
	std::vector<float> invW;
	unsigned spikes = 0;
	for (const auto& v : d.vertices) {
		QaPostVertex p{asFloat(v.xBits),asFloat(v.yBits),asFloat(v.zBits),1.f,
			asFloat(v.uBits),asFloat(v.vBits),color(v.baseColor),color(v.offsetColor)};
		for (float f : {p.x,p.y,p.z,p.u,p.v}) invalid += !std::isfinite(f);
		if (std::isfinite(p.z)) invW.push_back(p.z);
		spikes += std::abs(p.x) > 8192 || std::abs(p.y) > 8192;
		vertices.push_back(p);
		size_t i = vertices.size();
		if (i < 3 || (triangles && i % 3)) continue;
		const auto& a = vertices[i-3];
		const auto& b = vertices[i-2];
		double twice = std::abs((double(b.x)-a.x)*(double(p.y)-a.y) - (double(b.y)-a.y)*(double(p.x)-a.x));
		++total;
		if (!std::isfinite(twice)) continue;
		zero += twice == 0;
		sliver += twice > 0 && twice < 0.5;
		area += twice / 2;
	}
	const auto& b = d.bounds;
	json bbox = {b.minimumX,b.minimumY,b.maximumX,b.maximumY};
	if (invalid) bbox = {0,0,0,0};
	json row = {{"k","draw"},{"n",n},{"vblank",vb},{"pass_id",d.listType},{"render_pass",d.renderPass},{"render_gen",d.renderGeneration},
		{"owner_pc",owner},{"prim",triangles ? "triangle_list" : "triangle_strip"},{"vtx_count",vertices.size()},
		{"target",{{"w",d.targetWidth},{"h",d.targetHeight},{"fmt","pvr"},{"rtt",d.renderToTexture},
			{"guest_addr",hex(d.targetAddress,8)},{"packmode",d.packMode}}},
		{"tile_clip",{{"mode",(c >> 28) == 3 ? "inside" : (c >> 28) == 2 ? "outside" : "off"},{"rect",clipRect}}},
		{"viewport",{0,0,d.targetWidth,d.targetHeight,0,1}},{"scissor",scissor},
		{"blend",{{"enable",!triangles && (translucent || tsp.SrcInstr != 1 || tsp.DstInstr != 0)},
			{"src_rgb",factor(tsp.SrcInstr,true,false)},{"dst_rgb",factor(tsp.DstInstr,false,false)},
			{"op_rgb","add"},{"src_a",factor(tsp.SrcInstr,true,true)},{"dst_a",factor(tsp.DstInstr,false,true)},{"op_a","add"},
			{"logic_op","none"},{"write_mask",triangles ? 0 : 15}}},
		{"depth",{{"enable",true},{"write",punch || (!sorted && !isp.ZWriteDis)},{"func",depth[punch || sorted ? 6 : isp.DepthMode]},{"bias",0}}},
		{"alpha_test",{{"enable",punch},{"func",punch ? "greater_equal" : "always"},{"ref",punch ? PT_ALPHA_REF / 255.0 : 0.0}}},
		{"cull",cull[isp.CullMode]},{"prog_hash",hex(qa_fnv1a64(state,sizeof state)).substr(2)},
		{"textures",textures},{"bbox_px",bbox},{"nan_inf",invalid},
		{"rig",{{"tri_total",total},{"tri_zero_area",zero},{"tri_sliver",sliver},{"tri_area_px2",area}}},
		{"ext",{{"pcw",d.pcw},{"isp",d.isp},{"tsp",d.tsp},{"tcw",d.tcw},{"tsp1",d.tsp1},{"tcw1",d.tcw1},
			{"tile_clip",d.tileClip},{"list_type",d.listType},{"init_pc",owner},{"owner_class",int(d.ownerClass)}}}};
	row["fog"] = {{"mode",fogMode[tsp.FogCtrl]},{"fog_ctrl",unsigned(tsp.FogCtrl)},
		{"col_ram",hex(FOG_COL_RAM.full,8)},{"col_vert",hex(FOG_COL_VERT.full,8)},
		{"density",FOG_DENSITY.get()},{"density_bits",FOG_DENSITY.full},
		{"clamp_min",hex(FOG_CLAMP_MIN.full,8)},{"clamp_max",hex(FOG_CLAMP_MAX.full,8)},
		{"table_fnv1a64",hex(qa_fnv1a64(FOG_TABLE,128*sizeof(u32)))}};
	row["pvr"] = {{"shad_instr",shading[tsp.ShadInstr]},{"use_alpha",bool(tsp.UseAlpha)},
		{"ignore_tex_a",bool(tsp.IgnoreTexA)},{"offset_specular",bool(pcw.Offset)},
		{"shadow_receive",bool(pcw.Shadow)},{"two_volume",bool(pcw.Volume)},
		{"bump",pcw.Texture && tcw.PixelFmt == 4},{"vq",bool(tcw.VQ_Comp)},
		{"twiddled",tcw.PixelFmt == 5 || tcw.PixelFmt == 6 || !tcw.ScanOrder},
		{"stride_sel",bool(tcw.StrideSel)},{"autosort",d.autosort}};
	row["rig"]["coord_spike"] = spikes;
	if (!invW.empty()) {
		std::sort(invW.begin(),invW.end());
		row["rig"]["inv_w"] = {invW.front(),invW[invW.size()/2],invW.back()};
	}
	if (matrix) {
		float det = glm::determinant(glm::make_mat4(matrix->data()));
		row["rig"]["xf_det"] = det;
		row["rig"]["xf_nonfinite"] = std::count_if(matrix->begin(),matrix->end(),[](float f){ return !std::isfinite(f); });
		row["rig"]["xf_singular"] = std::abs(det) < 1e-8f;
	}
	if (geom) {
		QaDraw h{};
		h.vblank = vb;
		h.draw_n = n;
		h.topo = triangles ? QA_TRI_LIST : QA_TRI_STRIP;
		h.flags = QA_POST | QA_SCREEN_INV_W;
		h.post_vtx_count = uint32_t(vertices.size());
		h.post_vtx_stride_floats = 8;
		auto offset = _ftelli64(geom);
		size_t bytes = vertices.size() * sizeof(QaPostVertex);
		std::vector<uint8_t> payload;
		if (matrix) {
			h.flags |= QA_MATRICES;
			h.matrix_floats = 16;
			payload.resize(sizeof(*matrix) + bytes);
			memcpy(payload.data(),matrix->data(),sizeof(*matrix));
			if (bytes) memcpy(payload.data()+sizeof(*matrix),vertices.data(),bytes);
			bytes = payload.size();
		}
		const void *data = matrix ? static_cast<const void *>(payload.data()) : vertices.data();
		check(offset >= 0 && qa_geom_write(geom,h,data,bytes), "Geometry write failed");
		row["geom_ref"] = {{"offset",offset},{"bytes",sizeof h + bytes},{"matrix_kind",matrix ? "xmtrx" : "none"},
			{"matrix_count",matrix ? 1 : 0},{"pre_vtx_count",0},{"post_vtx_count",vertices.size()}};
	}
	return row;
}
}
