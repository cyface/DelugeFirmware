/*
 * Copyright © 2026 Synthstrom Audible Ltd
 *
 * This file is part of The Synthstrom Audible Deluge Firmware.
 *
 * The Synthstrom Audible Deluge Firmware is free software: you can redistribute it and/or modify it under the
 * terms of the GNU General Public License as published by the Free Software Foundation,
 * either version 3 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY;
 * without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along with this program.
 * If not, see <https://www.gnu.org/licenses/>.
 */

#include "plugin/host/plugin_host.h"
#include "hid/display/display.h"
#include "modulation/params/param_set.h"
#include "util/functions.h"
#include <cmath>
#include <utility>

namespace deluge::plugin {

namespace {

// The firmware's always_inline table helpers, given a real address so a plugin can reach them through the API
// table. One call per sample per channel; the #37 spike measured this pattern as free once warm.
[[gnu::noinline]] int32_t hostTanhAntialiased(int32_t input, uint32_t* lastWorkingValue, uint32_t saturationAmount) {
	return getTanHAntialiased(input, lastWorkingValue, saturationAmount);
}

[[gnu::noinline]] int32_t hostTanhUnknown(int32_t input, uint32_t saturationAmount) {
	return getTanHUnknown(input, saturationAmount);
}

[[gnu::noinline]] float hostExp2f(float x) {
	return exp2f(x);
}

// Float sine table the host API lends kernels (Plaits' lut_sine layout), filled before any kernel first runs.
float sineLut[DELUGE_PLUGIN_SINE_LUT_SIZE + 1];
bool sineLutReady = false;

void ensureSineLut() {
	if (sineLutReady) {
		return;
	}
	for (size_t i = 0; i <= DELUGE_PLUGIN_SINE_LUT_SIZE; i++) {
		sineLut[i] = sinf(2.0f * 3.14159265358979323846f * static_cast<float>(i)
		                  / static_cast<float>(DELUGE_PLUGIN_SINE_LUT_SIZE));
	}
	sineLutReady = true;
}

const DelugePluginHostApi kHostApi = {
    .version = DELUGE_PLUGIN_ABI_VERSION,
    .tanhAntialiased = hostTanhAntialiased,
    .tanhUnknown = hostTanhUnknown,
    .exp2f = hostExp2f,
    .sineLut = sineLut,
};

// A plugin renders straight onto the firmware's buffer, so the two frame layouts must agree.
static_assert(sizeof(DelugePluginStereoSample) == sizeof(StereoSample));
static_assert(offsetof(DelugePluginStereoSample, l) == offsetof(StereoSample, l));
static_assert(offsetof(DelugePluginStereoSample, r) == offsetof(StereoSample, r));

} // namespace

const DelugePluginHostApi& hostApi() {
	return kHostApi;
}

std::string_view displayName(const DelugePluginName& name) {
	return display->haveOLED() ? name.name : name.shortName;
}

// ---- active descriptors ------------------------------------------------------------------------------------------

namespace {
// Which descriptor each consumer sees. They start as the built-ins and are only ever moved by the boot-time scan
// of PLUGINS/ (plugin_loader.cpp), before any voice or FX chain has read them.
std::array<const DelugeFxPlugin*, kNumBuiltinFxPlugins> activeFxPlugins = kBuiltinFxPlugins;
} // namespace

const DelugeFxPlugin& activeFxPlugin(uint32_t index) {
	return *activeFxPlugins[index];
}

void installLoadedFxPlugin(uint32_t index, const DelugeFxPlugin& plugin) {
	activeFxPlugins[index] = &plugin;
}

// ---- insert FX -----------------------------------------------------------------------------------------------

namespace {
template <size_t... I>
std::array<FxPluginSlot, sizeof...(I)> makeSlots(std::index_sequence<I...>) {
	return {FxPluginSlot(activeFxPlugin(I))...};
}
} // namespace

FxPluginChain::FxPluginChain() : slots_(makeSlots(std::make_index_sequence<kNumBuiltinFxPlugins>{})) {
	ensureSineLut();
}

void FxPluginChain::process(std::span<StereoSample> buffer, UnpatchedParamSet& unpatched, uint32_t levelShift) {
	uint32_t bankIndex = 0;
	for (uint32_t i = 0; i < kNumBuiltinFxPlugins; i++) {
		const DelugeFxPlugin& plugin = slots_[i].plugin();
		int32_t params[kMaxParamsPerFxPlugin];
		for (uint32_t k = 0; k < plugin.numParams; k++) {
			params[k] = unpatched.getValue(fxBankParamId(bankIndex + k));
		}
		bankIndex += plugin.numParams;
		bool enabled = (plugin.isActive == nullptr) || (plugin.isActive(params) != 0);
		slots_[i].process(buffer, params, enabled, levelShift);
	}
}

// ---- self-check ----------------------------------------------------------------------------------------------

namespace {
// One block is enough to tell two kernels apart: an FX kernel works on every sample of the test signal it is fed.
constexpr uint32_t kSelfCheckFrames = 64;
constexpr uint32_t kSelfCheckStateBytes = 1024;

uint32_t fold(uint32_t checksum, int32_t value) {
	return (checksum * 31u) ^ static_cast<uint32_t>(value);
}

// A deterministic test signal: the same numbers on every boot and every device, so the checksums compare.
int32_t nextTestSample(uint32_t& seed) {
	seed = seed * 1664525u + 1013904223u;
	return static_cast<int32_t>(seed) >> 2;
}
} // namespace

uint32_t selfCheck(const DelugeFxPlugin& plugin) {
	if (plugin.reset == nullptr || plugin.render == nullptr || plugin.stateSize > kSelfCheckStateBytes
	    || plugin.numParams > kMaxParamsPerFxPlugin) {
		return 0;
	}
	ensureSineLut();
	alignas(8) uint8_t state[kSelfCheckStateBytes];
	DelugePluginStereoSample buffer[kSelfCheckFrames];
	uint32_t seed = 0x01234567u;
	for (uint32_t i = 0; i < kSelfCheckFrames; i++) {
		buffer[i].l = nextTestSample(seed);
		buffer[i].r = nextTestSample(seed);
	}
	int32_t params[kMaxParamsPerFxPlugin] = {};
	for (uint32_t i = 0; i < plugin.numParams; i++) {
		params[i] = 0x20000000; // well above any "off at the minimum", so the kernel actually does its work
	}
	plugin.reset(state);
	DelugeFxContext context = {.levelShift = 8};
	plugin.render(&kHostApi, state, params, &context, buffer, kSelfCheckFrames);
	uint32_t checksum = 0;
	for (uint32_t i = 0; i < kSelfCheckFrames; i++) {
		checksum = fold(fold(checksum, buffer[i].l), buffer[i].r);
	}
	return checksum != 0 ? checksum : 1u; // 0 is reserved for "did not run"
}

void FxPluginSlot::process(std::span<StereoSample> buffer, const int32_t* params, bool enabled, uint32_t levelShift) {
	if (!enabled) {
		active_ = false;
		return;
	}
	if (!active_) {
		active_ = true;
		plugin_->reset(state_);
	}
	DelugeFxContext context = {.levelShift = levelShift};
	plugin_->render(&kHostApi, state_, params, &context, reinterpret_cast<DelugePluginStereoSample*>(buffer.data()),
	                static_cast<uint32_t>(buffer.size()));
}

} // namespace deluge::plugin
