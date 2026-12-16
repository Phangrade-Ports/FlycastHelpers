#pragma once
#include "types.h"
#include <string>
#include <vector>

struct TA_context;
namespace qa {
const std::vector<TA_context *>& pendingContexts();
void framebufferHistory(u32 (&addresses)[2], bool restore);
}

// Share the normal FLYSAVE1 / legacy RZip paths, including slot restrictions.
bool dc_saveStateFile(int index, const u8 *pngData, u32 pngSize, const std::string& path,
		const std::vector<u8>& extra = {});
bool dc_loadStateFile(int index, const std::string& path, std::vector<u8> *png = nullptr,
		std::vector<u8> *extra = nullptr);
