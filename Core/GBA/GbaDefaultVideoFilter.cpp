#include "pch.h"
#include "GBA/GbaDefaultVideoFilter.h"
#include "GBA/GbaConsole.h"
#include "Shared/Video/DebugHud.h"
#include "Shared/Emulator.h"
#include "Shared/EmuSettings.h"
#include "Shared/RewindManager.h"
#include "Shared/SettingTypes.h"
#include "Shared/ColorUtilities.h"

#if defined(_MSC_VER)
	#define GBA_RESTRICT __restrict
#elif defined(__GNUC__) || defined(__clang__)
	#define GBA_RESTRICT __restrict__
#else
	#define GBA_RESTRICT
#endif

namespace {
	__forceinline uint32_t ConvertRgb555ToArgbFast(uint16_t rgb555)
	{
		//Fused bit-exact RGB555 -> ARGB8888 expansion matching ColorUtilities::Rgb555ToArgb:
		//`hi` places the 5-bit R, G, B channels into bits [23:19], [15:11], [7:3];
		//`(hi >> 5) & 0x00070707u` replicates each channel's top 3 bits into [18:16], [10:8], [2:0].
		uint32_t x = rgb555;
		uint32_t hi = ((x & 0x001Fu) << 19) | ((x & 0x03E0u) << 6) | ((x & 0x7C00u) >> 7);
		return 0xFF000000u | hi | ((hi >> 5) & 0x00070707u);
	}

	__forceinline uint32_t BlendPixelsFast(uint32_t a, uint32_t b)
	{
		return (((a ^ b) & 0xFFFEFEFEu) >> 1) + (a & b);
	}

	void ApplyDirectRaw(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i++) {
			out[i] = ConvertRgb555ToArgbFast(ppu[i]);
		}
	}

	void ApplyDirectBlend(const uint16_t* GBA_RESTRICT ppu, uint16_t* GBA_RESTRICT prev, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i++) {
			uint16_t prevRaw = prev[i];
			uint16_t curRaw = ppu[i];
			out[i] = BlendPixelsFast(ConvertRgb555ToArgbFast(prevRaw), ConvertRgb555ToArgbFast(curRaw));
			prev[i] = curRaw;
		}
	}

	void ApplyLut(const uint16_t* GBA_RESTRICT ppu, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		for(uint32_t i = 0; i < count; i += 4) {
			uint32_t v0 = pal[ppu[i + 0] & 0x7FFFu];
			uint32_t v1 = pal[ppu[i + 1] & 0x7FFFu];
			uint32_t v2 = pal[ppu[i + 2] & 0x7FFFu];
			uint32_t v3 = pal[ppu[i + 3] & 0x7FFFu];
			out[i + 0] = v0;
			out[i + 1] = v1;
			out[i + 2] = v2;
			out[i + 3] = v3;
		}
	}

	void ApplyLutBlendCached(const uint16_t* GBA_RESTRICT ppu, uint32_t* GBA_RESTRICT prevArgb, const uint32_t* GBA_RESTRICT pal, uint32_t* GBA_RESTRICT out, uint32_t count)
	{
		uint32_t curBuf[4];
		for(uint32_t i = 0; i < count; i += 4) {
			curBuf[0] = pal[ppu[i + 0] & 0x7FFFu];
			curBuf[1] = pal[ppu[i + 1] & 0x7FFFu];
			curBuf[2] = pal[ppu[i + 2] & 0x7FFFu];
			curBuf[3] = pal[ppu[i + 3] & 0x7FFFu];
			for(uint32_t j = 0; j < 4; j++) {
				uint32_t c = curBuf[j];
				out[i + j] = BlendPixelsFast(prevArgb[i + j], c);
				prevArgb[i + j] = c;
			}
		}
	}
}

GbaDefaultVideoFilter::GbaDefaultVideoFilter(Emulator* emu) : BaseVideoFilter(emu)
{
	_prevFrame = new uint16_t[GbaConstants::PixelCount];
	_prevArgb = new uint32_t[GbaConstants::PixelCount];
	memset(_prevFrame, 0, GbaConstants::PixelCount * sizeof(uint16_t));
	_gbaAdjustColors = _emu->GetSettings()->GetGbaConfig().GbaAdjustColors;
	InitLookupTable();
	std::fill_n(_prevArgb, GbaConstants::PixelCount, _useDirectRgb555 ? ConvertRgb555ToArgbFast(0) : _calculatedPalette[0]);
}

GbaDefaultVideoFilter::~GbaDefaultVideoFilter()
{
	delete[] _prevFrame;
	delete[] _prevArgb;
}

FrameInfo GbaDefaultVideoFilter::GetFrameInfo()
{
	return BaseVideoFilter::GetFrameInfo();
}

void GbaDefaultVideoFilter::InitLookupTable()
{
	VideoConfig config = _emu->GetSettings()->GetVideoConfig();
	bool hasColorOptions = config.Hue != 0 || config.Saturation != 0 || config.Brightness != 0 || config.Contrast != 0;
	_useDirectRgb555 = !_gbaAdjustColors && !hasColorOptions;

	if(!_useDirectRgb555) {
		InitConversionMatrix(config.Hue, config.Saturation);

		if(_gbaAdjustColors) {
			//Adjust colors to simulate LCD screen (uses the same formula as Ares).
			//Precompute the 32-entry input gamma curve (r/31)^4 and the 32x32 red
			//output table (since 0 * lb == 0.0 for all finite lb >= 0), preserving
			//the exact IEEE-754 operation order while cutting pow() calls by ~3x.
			constexpr double lcdGamma = 4.0;
			constexpr double outGamma = 2.2;
			double linear[32];
			for(int i = 0; i < 32; i++) {
				linear[i] = std::pow(i / 31.0, lcdGamma);
			}

			uint8_t adjR[32][32];
			for(int g = 0; g < 32; g++) {
				for(int r = 0; r < 32; r++) {
					adjR[g][r] = (uint8_t)std::min<double>(std::pow((0 * linear[0] + 50 * linear[g] + 240 * linear[r]) / 255, 1 / outGamma) * 0xFFFF / 280, 255);
				}
			}

			if(hasColorOptions) {
				for(int b = 0; b < 32; b++) {
					double lb = linear[b];
					int bBase = b << 10;
					for(int g = 0; g < 32; g++) {
						double lg = linear[g];
						int bgBase = bBase | (g << 5);
						for(int r = 0; r < 32; r++) {
							double lr = linear[r];
							uint8_t cr = adjR[g][r];
							uint8_t cg = (uint8_t)std::min<double>(std::pow((30 * lb + 230 * lg + 10 * lr) / 255, 1 / outGamma) * 0xFFFF / 280, 255);
							uint8_t cb = (uint8_t)std::min<double>(std::pow((220 * lb + 10 * lg + 50 * lr) / 255, 1 / outGamma) * 0xFFFF / 280, 255);
							ApplyColorOptions(cr, cg, cb, config.Brightness, config.Contrast);
							_calculatedPalette[bgBase | r] = 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
						}
					}
				}
			} else {
				for(int b = 0; b < 32; b++) {
					double lb = linear[b];
					int bBase = b << 10;
					for(int g = 0; g < 32; g++) {
						double lg = linear[g];
						int bgBase = bBase | (g << 5);
						for(int r = 0; r < 32; r++) {
							double lr = linear[r];
							uint8_t cr = adjR[g][r];
							uint8_t cg = (uint8_t)std::min<double>(std::pow((30 * lb + 230 * lg + 10 * lr) / 255, 1 / outGamma) * 0xFFFF / 280, 255);
							uint8_t cb = (uint8_t)std::min<double>(std::pow((220 * lb + 10 * lg + 50 * lr) / 255, 1 / outGamma) * 0xFFFF / 280, 255);
							_calculatedPalette[bgBase | r] = 0xFF000000u | ((uint32_t)cr << 16) | ((uint32_t)cg << 8) | cb;
						}
					}
				}
			}
		} else {
			for(int rgb555 = 0; rgb555 < 0x8000; rgb555++) {
				uint8_t r = ColorUtilities::Convert5BitTo8Bit(rgb555 & 0x1F);
				uint8_t g = ColorUtilities::Convert5BitTo8Bit((rgb555 >> 5) & 0x1F);
				uint8_t b = ColorUtilities::Convert5BitTo8Bit((rgb555 >> 10) & 0x1F);
				ApplyColorOptions(r, g, b, config.Brightness, config.Contrast);
				_calculatedPalette[rgb555] = 0xFF000000u | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
			}
		}

		if(_blendFrames) {
			ApplyLut(_prevFrame, _calculatedPalette, _prevArgb, GbaConstants::PixelCount);
		}
	}

	_videoConfig = config;
}

void GbaDefaultVideoFilter::OnBeforeApplyFilter()
{
	VideoConfig config = _emu->GetSettings()->GetVideoConfig();
	GbaConfig gbaConfig = _emu->GetSettings()->GetGbaConfig();

	bool adjustColors = gbaConfig.GbaAdjustColors;
	if(_videoConfig.Hue != config.Hue || _videoConfig.Saturation != config.Saturation || _videoConfig.Contrast != config.Contrast || _videoConfig.Brightness != config.Brightness || _gbaAdjustColors != adjustColors) {
		_gbaAdjustColors = adjustColors;
		InitLookupTable();
	}
	bool blendFrames = gbaConfig.BlendFrames && !_emu->GetRewindManager()->IsRewinding() && !_emu->IsPaused();
	if(_blendFrames != blendFrames) {
		_blendFrames = blendFrames;
		memset(_prevFrame, 0, GbaConstants::PixelCount * sizeof(uint16_t));
		if(_blendFrames && !_useDirectRgb555) {
			std::fill_n(_prevArgb, GbaConstants::PixelCount, _calculatedPalette[0]);
		}
	}

	_videoConfig = config;
}

void GbaDefaultVideoFilter::ApplyFilter(uint16_t* ppuOutputBuffer)
{
	uint32_t* out = GetOutputBuffer();
	constexpr uint32_t pixelCount = GbaConstants::PixelCount;
	static_assert((pixelCount % 4) == 0, "GbaConstants::PixelCount must be a multiple of 4");

	if(_useDirectRgb555) {
		if(_blendFrames) {
			ApplyDirectBlend(ppuOutputBuffer, _prevFrame, out, pixelCount);
		} else {
			ApplyDirectRaw(ppuOutputBuffer, out, pixelCount);
		}
	} else {
		if(_blendFrames) {
			ApplyLutBlendCached(ppuOutputBuffer, _prevArgb, _calculatedPalette, out, pixelCount);
			memcpy(_prevFrame, ppuOutputBuffer, pixelCount * sizeof(uint16_t));
		} else {
			ApplyLut(ppuOutputBuffer, _calculatedPalette, out, pixelCount);
		}
	}
}
