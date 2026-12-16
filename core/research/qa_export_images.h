#pragma once
#include "qa_export_draw.h"
#include <filesystem>
#include <fstream>
#include <stb_image_write.h>

namespace qa {
inline std::string numbered(const char *prefix, unsigned n, const char *suffix = "")
{
	char name[80];
	snprintf(name,sizeof name,"%s%06u%s",prefix,n,suffix);
	return name;
}

inline void writePng(const std::filesystem::path& path, unsigned w, unsigned h, const std::vector<u8>& rgb)
{
	std::ofstream png;
	png.exceptions(std::ios::badbit | std::ios::failbit);
	png.open(path,std::ios::binary);
	stbi_flip_vertically_on_write(0);
	check(stbi_write_png_to_func([](void *p, void *buf, int size) {
		static_cast<std::ofstream *>(p)->write(static_cast<char *>(buf),size);
	},&png,w,h,3,rgb.data(),0) != 0,"PNG write failed");
	png.close();
}

inline void writeChannelPng(const std::filesystem::path& path, unsigned w, unsigned h, const std::vector<u8>& rgb)
{
	// GPU packs render at 640x480. Sample other framebuffer sizes without blending adjacent taps.
	if (w == 640 && h == 480)
		return writePng(path,w,h,rgb);
	check(w && h && rgb.size() == size_t(w)*h*3, "Invalid QA channel image");
	std::vector<u8> scaled(640*480*3);
	for (unsigned y = 0; y < 480; ++y)
		for (unsigned x = 0; x < 640; ++x) {
			auto src = (2*y+1)*h/960*w + (2*x+1)*w/1280;
			memcpy(&scaled[(y*640+x)*3],&rgb[src*3],3);
		}
	writePng(path,640,480,scaled);
}

inline void screenshot(const std::filesystem::path& dir, unsigned vb)
{
	int w = 0, h = 0;
	std::vector<u8> rgb;
	check(renderer != nullptr, "Renderer unavailable");
	if (!renderer->GetLastFrame(rgb,w,h)) {
		FramebufferInfo info;
		info.update();
		renderer->RenderFramebuffer(info);
		check(renderer->GetLastFrame(rgb,w,h), "Framebuffer readback failed");
	}
	check(w > 0 && h > 0 && rgb.size() == size_t(w)*h*3, "Invalid frame");
	std::filesystem::create_directories(dir / "frames");
	auto path = dir / "frames" / numbered("frame_",vb,".png");
	writePng(path,w,h,rgb);
	// Preserve consumers of the original vblank filename.
	auto alias = dir / "frames" / numbered("vblank_",vb,".png");
	std::error_code ec;
	if (!std::filesystem::exists(alias))
		std::filesystem::create_hard_link(path,alias,ec);
	if (ec || !std::filesystem::equivalent(path,alias,ec))
		std::filesystem::copy_file(path,alias,std::filesystem::copy_options::overwrite_existing);
}

struct PassDump {
	std::vector<u8> previous;
	json rows = json::array();

	void add(const std::filesystem::path& dir, const char *list, unsigned pass, unsigned draws,
			unsigned addr, bool rtt, unsigned w, unsigned h, std::vector<u8> rgb)
	{
		// The first readback precedes the color clear on this target.
		if (list) {
			check(previous.size() == rgb.size(), "Pass target dimensions changed");
			size_t changed = 0;
			for (size_t i = 0; i < rgb.size(); i += 3)
				changed += memcmp(previous.data()+i,rgb.data()+i,3) != 0;
			char name[40];
			snprintf(name,sizeof name,"pass_%02u.png",unsigned(rows.size()));
			std::filesystem::create_directories(dir);
			writePng(dir / name,w,h,rgb);
			rows.push_back({{"pass_id",rows.size()},{"render_pass",pass},{"list_type",list},{"png",name},
				{"draws_in_pass",draws},{"changed_pixels",changed},{"target_vram_addr",hex(addr,8)},
				{"rtt",rtt},{"w",w},{"h",h},{"fmt","B8G8R8A8_UNORM"}});
		}
		previous = std::move(rgb);
	}

	void finish(const std::filesystem::path& dir, unsigned vb)
	{
		std::filesystem::create_directories(dir);
		std::ofstream out;
		out.exceptions(std::ios::badbit | std::ios::failbit);
		out.open(dir / "passes.json");
		out << json{{"schema","phangrade.emu_export.passes.v1"},{"vblank",vb},{"passes",rows}}.dump(2) << '\n';
		out.close();
		rows.clear();
		previous.clear();
	}
};
}
