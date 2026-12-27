#pragma once
#include "pch.h"
#include "Shared/Video/BaseVideoFilter.h"
#include "Shared/SettingTypes.h"

class Emulator;

class GbaDefaultVideoFilter : public BaseVideoFilter
{
private:
	uint32_t _calculatedPalette[0x8000] = {};
	VideoConfig _videoConfig = {};

	uint16_t* _prevFrame = nullptr;
	uint32_t* _prevArgb = nullptr;
	bool _blendFrames = false;
	bool _gbaAdjustColors = false;
	bool _useDirectRgb555 = false;

	void InitLookupTable();

protected:
	void OnBeforeApplyFilter() override;
	FrameInfo GetFrameInfo() override;

public:
	GbaDefaultVideoFilter(Emulator* emu);
	~GbaDefaultVideoFilter();

	void ApplyFilter(uint16_t* ppuOutputBuffer) override;
};
