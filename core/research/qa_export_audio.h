#pragma once
#include "qa_export_draw.h"
#include "hw/aica/sgc_if.h"
#include "research/aica_observation.h"

namespace qa {
inline json channels(uint64_t mask)
{
	auto snapshot = aica::sgc::captureResearchCheckpoint();
	mask |= snapshot.activeChannelMask;
	json result = json::array();
	for (unsigned i = 0; i < 64; ++i) {
		if (!(mask & (1ull << i))) continue;
		auto& c = snapshot.channels[i];
		auto reg = &snapshot.registers[128*i];
		unsigned pitch = reg[24] | (reg[25] << 8);
		result.push_back({{"channel",i},{"enabled",c.enabled},{"sa",c.sampleAddress},{"ca",c.currentAddress},
			{"pcms",(reg[0] >> 7) | ((reg[1] & 1) << 1)},{"oct",(pitch >> 11) & 15},{"fns",pitch & 1023},
			{"step",c.step},{"sample0",c.sample0},{"sample1",c.sample1},{"looped",c.looped},
			{"adpcm_last_quant",c.adpcmLastQuant},{"adpcm_loop_quant",c.adpcmLoopQuant},
			{"aeg",c.aegValue},{"aeg_state",c.aegState},{"feg",c.fegValue},{"feg_state",c.fegState},
			{"lfo_counter",c.lfoCounter},{"lfo_state",c.lfoState}});
	}
	return result;
}

struct AudioWindow {
	uint64_t voices = 0, keyOn = 0, keyOff = 0;
	unsigned suppressed = 0;
	double dry = 0, dsp = 0, cdda = 0;

	void observe(const research::AicaObservation& a, std::vector<int16_t>& pcm)
	{
		voices |= a.activeChannelMask;
		keyOn |= a.keyOnMask;
		keyOff |= a.keyOffMask;
		suppressed += a.type == research::AicaObservationType::SampleSuppressed;
		if (a.type != research::AicaObservationType::SampleFrame) return;
		pcm.push_back(a.finalLeft);
		pcm.push_back(a.finalRight);
		auto power = [](double l, double r) { return l*l + r*r; };
		dry += power(a.dryLeft,a.dryRight);
		dsp += power(a.dspContributionLeft,a.dspContributionRight);
		cdda += power(a.cddaContributionLeft,a.cddaContributionRight);
	}

	json record(const std::vector<int16_t>& pcm, uint64_t samples, bool capture) const
	{
		auto rms = [&](double p) { return pcm.empty() ? 0. : std::sqrt(p/pcm.size()); };
		json row = {{"samples_this_vblank",pcm.size()/2},{"samples_total",samples},
			{"pcm_vblank_digest",hex(qa_fnv1a64(pcm.data(),pcm.size()*2))},
			{"active_voices",std::bitset<64>(voices).count()},{"active_voice_mask_lo",hex(voices)},
			{"key_on_mask",hex(keyOn)},{"key_off_mask",hex(keyOff)},{"suppressed_samples",suppressed},
			{"dry_rms",rms(dry)},{"dsp_rms",rms(dsp)},{"cdda_rms",rms(cdda)},
			{"dsp_active",config::DSPEnabled.get()},{"ring_or_dma_cursor",hex(aica::dsp::state.MDEC_CT,8)}};
		if (capture) row["channels"] = channels(voices | keyOn);
		return row;
	}
};
}
