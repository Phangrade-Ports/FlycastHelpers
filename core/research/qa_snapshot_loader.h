#pragma once
#include "qa_export_cli.h"

namespace qa {
// The input file is verified and indexed before boot. A frame index is relative
// to baseVblank, starting at zero for the first recorded GPU submission.
void loadSnapshot(Options& opt, Replay& replay, uint32_t& baseVblank);
void prepareSnapshotFrame(unsigned index);
void renderSnapshotFrame(unsigned index);
}
