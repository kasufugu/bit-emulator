/*  This file is part of Saturn.emu.

	Saturn.emu is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Saturn.emu is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with Saturn.emu.  If not, see <http://www.gnu.org/licenses/> */

module;
#include <mednafen/mednafen.h>
#include <mednafen/cdrom/CDInterface.h>
#include <mednafen/state-driver.h>
#include <mednafen/hash/md5.h>
#include <ss/ss.h>
#include <ss/cdb.h>
#include <ss/cart.h>
#include <ss/stvio.h>
#include <ss/smpc.h>
#include <ss/vdp2.h>
#include "mdfnDefs.hh"

module system;

extern "C++" namespace MDFN_IEN_SS
{
extern bool ResetPending;

void SaveBackupRAM(IG::FileIO&);
void LoadBackupRAM(IG::FileIO&);
}

// PERFDIAG diag5 (diagnostic-only): defined in EmuSystemTask.cc;
// extern "C++" so the declarations are not module-partition mangled
static int diag14FieldEven{}, diag14FieldOdd{}, diag14FieldRepeat{}, diag14WeaveBob{};
static int diag14LastDrawnField = -1;
static bool diag14InRenderFramebuffer{};
static int diag14AudioFades{}; // PERFDIAG diag14: MidSync fade-in triggers

extern "C++" namespace EmuEx
{
void setDiagPitchStretch(bool);
void setDiagDynamicRate(bool);
void setDiagAudioBufferMultiplier(int);
void setDiagAsyncPacing(bool); // PERFDIAG diag28: apply fast-mode default at load
void setDiagHybridPacing(bool); // PERFDIAG diag37: Hybrid pacing A/B (default off)
}

namespace EmuEx
{

constexpr EmuSystem::BackupMemoryDirtyFlags sramDirtyBit = bit(0);
constexpr EmuSystem::BackupMemoryDirtyFlags nvramDirtyBit = bit(1);
constexpr EmuSystem::BackupMemoryDirtyFlags rtcDirtyBit = bit(2);
constexpr EmuSystem::BackupMemoryDirtyFlags eepromDirtyBit = bit(3);

extern "C++" std::string_view EmuSystem::shortSystemName() const { return "Saturn"; }
extern "C++" std::string_view EmuSystem::systemName() const { return "Sega Saturn"; }

void SaturnSystem::loadCartNV(EmuApp& app, FileIO& io)
{
	using namespace MDFN_IEN_SS;
	const char* ext = nullptr;
	void* nv_ptr = nullptr;
	bool nv16 = false;
	uint64 nv_size = 0;
	CART_GetNVInfo(&ext, &nv_ptr, &nv16, &nv_size);
	if(!ext)
		return;
	auto fullExt = saveExtMDFN(ext, noMD5InFilenames);
	if(!io)
		io = app.appContext().openFileUri(app.contentSaveFilePath(fullExt), OpenFlags::testCreateFile());
	if(!io)
		throw std::runtime_error(std::format("Error opening {}, please verify save path has write access", contentNameExt(fullExt)));
	auto buff = io.buffer();
	if(!hasGzipHeader(buff))
	{
		log.warn("skipped loading cart memory due to missing gzip header");
		return;
	}
	auto outputSize = uncompressGzip({static_cast<uint8*>(nv_ptr), size_t(nv_size)}, buff);
	if(!outputSize)
		throw std::runtime_error("Error uncompressing cart memory");
	if(nv16)
	{
		for(uint64 i = 0; i < nv_size; i += 2)
		{
			void* p = (uint8*)nv_ptr + i;
			MDFN_ennsb<uint16>(p, MDFN_de16msb(p));
		}
	}
}

void SaturnSystem::saveCartNV(FileIO &io)
{
	using namespace MDFN_IEN_SS;
	if(!io)
		return;
	const char* ext = nullptr;
	void* nv_ptr = nullptr;
	bool nv16 = false;
	uint64 nv_size = 0;
	CART_GetNVInfo(&ext, &nv_ptr, &nv16, &nv_size);
	if(!ext)
		return;
	DynArray<uint8_t> compBuff{size_t(nv_size)};
	DynArray<uint8_t> byteSwapBuff;
	if(nv16)
	{
		log.info("byte swapping cart RAM for file");
		byteSwapBuff.reset(nv_size);
		for(uint64 i = 0; i < nv_size; i += 2)
		{
			void* p = (uint8*)nv_ptr + i;
			void* byteSwapPtr = (uint8*)byteSwapBuff.data() + i;
			MDFN_enmsb<uint16>(byteSwapPtr, MDFN_densb<uint16>(p));
		}
		nv_ptr = byteSwapBuff.data();
	}
	compBuff.trim(compressGzip(compBuff, {static_cast<uint8*>(nv_ptr), size_t(nv_size)}, MDFN_GetSettingI("filesys.state_comp_level")));
	io.truncate(0);
	io.write(compBuff.span(), 0);
}

void SaturnSystem::loadBackupMemory(EmuApp &app)
{
	using namespace MDFN_IEN_SS;
	log.info("loading backup memory");
	if(ActiveCartType == CART_STV)
	{
		app.setupStaticBackupMemoryFile(stvEepromFileIO, saveExtMDFN("seep", noMD5InFilenames), 0x80);
		STVIO_LoadNV(stvEepromFileIO);
	}
	app.setupStaticBackupMemoryFile(rtcFileIO, saveExtMDFN("smpc", noMD5InFilenames), 12);
	SMPC_LoadNV(rtcFileIO);
	app.setupStaticBackupMemoryFile(backupRamFileIO, saveExtMDFN("bkr", noMD5InFilenames), 32768);
	LoadBackupRAM(backupRamFileIO);
	loadCartNV(app, cartRamFileIO);
}

void SaturnSystem::onFlushBackupMemory(EmuApp &, BackupMemoryDirtyFlags flags)
{
	using namespace MDFN_IEN_SS;
	if(!hasContent())
		return;
	log.info("saving backup memory");
	if(flags & sramDirtyBit && backupRamFileIO)
		SaveBackupRAM(backupRamFileIO);
	if(flags & nvramDirtyBit && cartRamFileIO)
		saveCartNV(cartRamFileIO);
	if(ActiveCartType == CART_STV && flags & eepromDirtyBit && stvEepromFileIO)
		STVIO_SaveNV(stvEepromFileIO);
	if(flags & rtcDirtyBit && rtcFileIO)
		SMPC_SaveNV(rtcFileIO);
}

WallClockTimePoint SaturnSystem::backupMemoryLastWriteTime(const EmuApp &app) const
{
	return appContext().fileUriLastWriteTime(savePathMDFN(app, 0, "bkr", noMD5InFilenames).c_str());
}

FS::FileString SaturnSystem::stateFilename(int slot, std::string_view name) const
{
	return stateFilenameMDFN(*MDFNGameInfo, slot, name, 'q', noMD5InFilenames);
}

void SaturnSystem::closeSystem()
{
	mdfnGameInfo.CloseGame();
	clearCDInterfaces(CDInterfaces);
	backupRamFileIO = {};
	cartRamFileIO = {};
	stvEepromFileIO = {};
	rtcFileIO = {};
}

WSize SaturnSystem::multiresVideoBaseSize() const { return {704, 0}; }

static FrameRate makeFrameRate(uint8 InterlaceMode)
{
	using namespace MDFN_IEN_SS;
	const double masterClock = VDP2::PAL ? 1734687500. : 1746818181.8181818181;
	const double vdpClock = masterClock / 61. / 4.;
	if(VDP2::PAL)
	{
		const double lines = InterlaceMode ? 312.5 : 313.;
		return vdpClock / (454.99 * lines);
	}
	else
	{
		const double lines = InterlaceMode ? 262.5 : 263.;
		return vdpClock / (454.99 * lines);
	}
}

static std::vector<std::string> m3uFilenames(auto &io)
{
	std::vector<std::string> filenames;
	auto in = IStream<MapIO>{MapIO{io}};
	for(std::string line; std::getline(in, line);)
	{
		if(line.back() == '\r') // ignore CR on Windows text files
			line.pop_back();
		filenames.emplace_back(std::move(line));
		if(filenames.size() > 15)
			break;
	}
	return filenames;
}

static bool isM3U(std::string_view s)
{
	return endsWithAnyCaseless(s, ".m3u");
}

static ArchiveIO scanCDImages(ArchiveIO arch)
{
	// prioritize .m3u in archives
	bool hasM3U = FS::seekFileInArchive(arch, [](auto &entry) { return isM3U(entry.name()); });
	if(hasM3U)
	{
		SaturnSystem::log.info("found M3U:{}", arch.name());
		return arch;
	}
	else
	{
		arch.rewind();
		return FS::findFileInArchive(std::move(arch), [](auto &entry) { return AppMeta::defaultFsFilter(entry.name()); });
	}
}

// diag39: user-facing mode switches are Compatibility Mode (per game)
// and Async Pacing Off/Hybrid/Full (global, Hybrid default). Compatibility OFF = fast mode: SH2 dynarec
// (slice512/MemWait+4/Strict RAM Sync defaults live in the core) + the
// user's Async Pacing choice honoured as-is + the stored Deinterlace
// choice (Weave by default). Compatibility ON = original behaviour:
// interpreter + effective pacing forced Off + Bob forced as the
// effective deinterlace only; stored Async Pacing/Deinterlace choices
// are never overwritten, so turning it OFF restores them. The diag
// pacing flags always hold the effective value. Live-switchable, same
// mechanism as the former Diag toggles.

// Product fast-mode defaults (frozen 2026-12-20): dynarec with
// slice 512 / Strict RAM Sync cap 128 / MemWait +4 live in the core;
// the former diagnostic probes are fixed Off here so no external
// input can change them. Timing cache / cache visibility stay Off.
void SaturnSystem::applyFastModeDefaults()
{
 diagDynarecMasterInterp = false;
 diagDynarecIntYield = false;
 diagDmaSync = false;
 diagTimingCache = false;
 diagMemWaitValue = 4; diagDynarecMemWait1=false; diagDynarecMemWait2=false; diagDynarecMemWait4=true; diagDynarecMemWait8=false; diagMemWait0=false;
 MDFN_IEN_SS::SS_SetDiagSH2DynarecMasterInterp(false);
 MDFN_IEN_SS::SS_SetDiagTcache(false);
 MDFN_IEN_SS::SS_SetDiagTcScale(100);
 MDFN_IEN_SS::SS_SetDiagTcWho(0);
 MDFN_IEN_SS::SS_SetDiagVcache(false);
 MDFN_IEN_SS::SS_SetDiagVcWho(0);
 MDFN_IEN_SS::SS_SetDiagVcSync(false);
 MDFN_IEN_SS::SS_SetDiagVcBios(false);
 MDFN_IEN_SS::SS_SetDiagTcWhere(0, 0);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecIntYield(false);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecDmaSync(false);
 MDFN_IEN_SS::SS_SetDiagDmaEndDelay(0);
 MDFN_IEN_SS::SS_SetDiagVbSync(false);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecMemWait1(false);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecMemWait2(false);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecMemWait4(true);
 MDFN_IEN_SS::SS_SetDiagSH2DynarecMemWait8(false);
}

void SaturnSystem::applyModeSettings()
{
	applyFastModeDefaults();
	diagSH2Dynarec = !compatibilityMode;
	MDFN_IEN_SS::SS_SetDiagSH2Dynarec(diagSH2Dynarec);
	int effectivePacing = compatibilityMode ? 0 : asyncPacingMode;
	diagAsyncPacing = effectivePacing == 2;
	setDiagAsyncPacing(diagAsyncPacing);
	diagHybridPacing = effectivePacing == 1;
	setDiagHybridPacing(diagHybridPacing);

	// Audio countermeasures stay Off (user judgement 2026-12-20:
	// no lag feel first, occasional OP cuts acceptable).
	setDiagPitchStretch(false);
	setDiagDynamicRate(false);
	setDiagAudioBufferMultiplier(1);
}

void SaturnSystem::loadContent(IO &io, EmuSystemCreateParams, OnLoadProgressDelegate)
{
	applyModeSettings(); // diag39: session/global options already loaded; apply before execution
	bool isArchive = EmuApp::hasArchiveExtension(contentFileName());
	auto unloadCD = scopeGuard([&]() { clearCDInterfaces(CDInterfaces); });
	if(isArchive)
	{
		auto cdImgFile = scanCDImages(ArchiveIO{std::move(io)});
		if(!cdImgFile)
			throw std::runtime_error("No recognized file extensions in archive");
		contentFileName_ = cdImgFile.name();
		std::vector<std::string> filenames;
		if(endsWithAnyCaseless(cdImgFile.name(), ".m3u"))
		{
			filenames = m3uFilenames(cdImgFile);
		}
		else
		{
			filenames.emplace_back(cdImgFile.name());
		}
		ArchiveVFS archVFS{std::move(cdImgFile)};
		for(auto &fn : filenames)
		{
			// diag48: image_memcache must stay true for a custom VFS
			// (CDInterface::Open rejects archive loading otherwise, which
			// broke zip launching in diag40-47). This does not double-copy:
			// ArchiveVFS returns a MemoryStream and Mednafen's
			// MemoryStream(Stream*) constructor steals its buffer via
			// dynamic_cast instead of copying, so peak stays 1x image size.
			CDInterfaces.emplace_back(CDInterface::Open(&archVFS, std::move(fn), true, 0));
		}
	}
	else
	{
		bool isCHD = endsWithAnyCaseless(contentFileName(), ".chd");
		if(contentDirectory().empty() && !isCHD)
		{
			throwMissingContentDirError();
		}
		std::vector<std::string> filenames;
		if(isM3U(contentFileName()))
		{
			filenames = m3uFilenames(io);
			for(auto &fn : filenames)
			{
				fn = contentDirectory(fn);
			}
		}
		else
		{
			filenames.emplace_back(contentLocation());
		}
		for(auto &fn : filenames)
		{
			CDInterfaces.emplace_back(CDInterface::Open(&NVFS, std::move(fn), false, 0));
		}
	}
	if(!CDInterfaces.size())
		throw std::runtime_error("No disc images found");
	writeCDMD5(mdfnGameInfo, CDInterfaces);
	mdfnGameInfo.LoadCD(&CDInterfaces);
	MDFN_IEN_SS::CDB_SetDisc(false, CDInterfaces[0]);
	unloadCD.cancel();
	mdfnGameInfo.SetInput(12, "builtin", reinterpret_cast<uint8*>(&inputBuff[12]));
	applyInputConfig(EmuApp::get(appContext()));
	if(!videoLines)
	{
		videoLines = MDFN_IEN_SS::VDP2::PAL ? defaultPalLines : defaultNtscLines;
		updateVideoSettings();
	}
	updatePixmap(mSurfacePix.format());
	mSurfacePix.clear();
	lastInterlaceMode = MDFN_IEN_SS::VDP2::InterlaceMode;
	frameRate_ = makeFrameRate(MDFN_IEN_SS::VDP2::InterlaceMode);
}

bool SaturnSystem::onVideoRenderFormatChange(EmuVideo&, PixelFormat fmt)
{
	updatePixmap(fmt);
	return false;
}

void SaturnSystem::updatePixmap(PixelFormat fmt)
{
	mSurfacePix = {{{mdfnGameInfo.fb_width, mdfnGameInfo.fb_height}, fmt}, pixBuff};
}

FrameRate SaturnSystem::frameRate() const { return frameRate_; }

void SaturnSystem::configAudioRate(FrameRate outputFrameRate, int outputRate)
{
	espec.SoundRate = audioMixRate(outputRate, outputFrameRate);
}

// PERFDIAG diag14 (diagnostic-only): drawn-field parity tracking for the
// interlace investigation. In interlaced modes each guest frame carries
// one field; the surface holds both fields' lines, and a skipped frame
// (espec.skip) does not update its field's lines (vdp2_render DrawLine
// returns early). Normal pacing runs advanced-1 skip frames + 1 drawn
// frame per callback, so with an even advanced count the drawn parity
// locks to one field: Bob then shows a single field (alternate lines
// missing) and Weave composites a stale other field (horizontal lines /
// ghosting on detailed areas such as the VF2 character face). Async
// budget pacing draws (nearly) every frame in sequence, so parity
// alternates regularly -- which is why Bob+Async stops the flicker and
// Weave+Async loses the residual image. Counters go to the perf log;
// the Weave guard in MDFND_commitVideoFrame falls back to Bob extraction
// when the drawn parity repeats (other field provably stale).

void SaturnSystem::runFrame(EmuSystemTaskContext taskCtx, EmuVideo *video, EmuAudio *audio)
{
	static constexpr size_t maxAudioFrames = 48000 / AppMeta::minFrameRate;
	static constexpr size_t maxLineWidths = maxFrameBuffHeight;
	using namespace Mednafen;
	int16 audioBuff[maxAudioFrames * 2];
	espec.audio = audio;
	espec.SoundBuf = audio ? audioBuff : nullptr;
	espec.SoundBufMaxSize = audio ? maxAudioFrames : 0;
	espec.SoundBufSize = 0;
	espec.taskCtx = taskCtx;
	espec.video = video;
	espec.skip = !video;
	auto mSurface = toMDFNSurface(mSurfacePix);
	espec.surface = &mSurface;
	int32 lineWidths[maxLineWidths];
	lineWidths[0] = lineWidths[1] = 0; // first line widths are not always set by emulation code
	espec.LineWidths = lineWidths;
	mdfnGameInfo.Emulate(&espec);
	if(lastInterlaceMode != MDFN_IEN_SS::VDP2::InterlaceMode) [[unlikely]]
	{
		lastInterlaceMode = MDFN_IEN_SS::VDP2::InterlaceMode;
		frameRate_ = makeFrameRate(MDFN_IEN_SS::VDP2::InterlaceMode);
		onFrameRateChanged();
	}
}

void SaturnSystem::reset(EmuApp &, ResetMode mode)
{
	assume(hasContent());
	if(mode == ResetMode::SOFT)
	{
		MDFN_IEN_SS::ResetPending = true;
	}
	else
	{
		MDFN_IEN_SS::SS_Reset(true);
	}
}

int SaturnSystem::currentDiscId() const { return findIndex(CDInterfaces, MDFN_IEN_SS::Cur_CDIF); }

void SaturnSystem::setDisc(int id)
{
	auto currId = currentDiscId();
	if(currId == id)
		return;
	log.info("ejecting disc");
	MDFN_IEN_SS::CDB_SetDisc(true, nullptr);
	if(id != -1)
	{
		log.info("inserting disc:{}", id);
		MDFN_IEN_SS::CDB_SetDisc(false, CDInterfaces[id]);
	}
}

void SaturnSystem::updateVideoSettings()
{
	MDFN_IEN_SS::VDP2::SetGetVideoParams(&mdfnGameInfo, true, videoLines.first, videoLines.last, showHOverscan, false);
}

void SaturnSystem::renderFramebuffer(EmuVideo &video)
{
	espec.taskCtx = {};
	espec.video = &video;
	int32 lineWidths[2]{video.size().x};
	espec.LineWidths = lineWidths;
	diag14InRenderFramebuffer = true; // PERFDIAG diag14: not a drawn guest frame
	MDFND_commitVideoFrame(&espec);
	diag14InRenderFramebuffer = false; // PERFDIAG diag14
}

double SaturnSystem::videoAspectRatioScale() const
{
	const double horizontalScaler = 352. / 341.; // full pixel width / cropped width
	const double widescreenScaler = 4. / 3.; // scale 4:3 to 16:9
	const bool isWidescreen = widescreenMode == WidescreenMode::On;
	const double baseLines = 224.;
	assume(videoLines.size() != 0);
	const double lineAspectScaler = baseLines / videoLines.size();
	return (correctLineAspect ? lineAspectScaler : 1.)
		* (showHOverscan ? horizontalScaler : 1.)
		* (isWidescreen ? widescreenScaler : 1.);
}

size_t SaturnSystem::stateSize() { return currStateSize; }
void SaturnSystem::readState(EmuApp&, std::span<uint8_t> buff) { readStateMDFN(buff); }
size_t SaturnSystem::writeState(std::span<uint8_t> buff, SaveStateFlags flags) { return writeStateMDFN(buff, flags); }

}

extern "C++" namespace Mednafen
{

void MDFN_MidSync(EmulateSpecStruct *espec, const unsigned flags)
{
	if(!espec->audio)
		return;
	// PERFDIAG diag14: fade in after a production gap. First-time dynarec
	// compilation (boot) stalls the emulation thread, the audio ring
	// underruns to zero padding, and playback then resumes abruptly at
	// whatever sample the guest produced next -- the boot-time pop.
	// EmuAudio pads underruns with hard zeros and resumes at full level;
	// ramping the first ~1024 frames after a >35ms gap (or the very first
	// write) removes the resume edge. Normal MidSync cadence is twice per
	// frame (~8ms), so this does not trigger in steady playback.
	{
		static IG::SteadyClockTimePoint diag14LastWrite{};
		// PERFDIAG diag15: longer fade (4096 frames, ~93ms) and lower gap
		// threshold; diag14's 1024-frame fade turned the boot pop into an
		// audible stutter, i.e. the compile hitch gap itself remains.
		static constexpr int diag15FadeLen = 4096;
		static int diag14FadePos = diag15FadeLen; // >=len: no fade in progress
		const auto now = IG::SteadyClock::now();
		const bool gap = !diag14LastWrite.time_since_epoch().count()
			|| now - diag14LastWrite > IG::Milliseconds{25};
		diag14LastWrite = now;
		if(gap && espec->SoundBufSize > 0)
		{
			diag14FadePos = 0;
			diag14AudioFades++;
		}
		if(diag14FadePos < diag15FadeLen && espec->SoundBufSize > 0)
		{
			const int n = std::min<int>(espec->SoundBufSize, diag15FadeLen - diag14FadePos);
			for(int i = 0; i < n; i++)
			{
				const int gain = diag14FadePos + i; // 0..len-1 of len
				espec->SoundBuf[i * 2] = int16(espec->SoundBuf[i * 2] * gain / diag15FadeLen);
				espec->SoundBuf[i * 2 + 1] = int16(espec->SoundBuf[i * 2 + 1] * gain / diag15FadeLen);
			}
			diag14FadePos += n;
		}
	}
	//log.debug("{} audio frames", espec.SoundBufSize);
	espec->audio->writeFrames(espec->SoundBuf, std::exchange(espec->SoundBufSize, 0));
}

void MDFND_commitVideoFrame(EmulateSpecStruct *espec)
{
	auto &sys = static_cast<const EmuEx::SaturnSystem&>(*espec->sys);
	int width = std::max(espec->LineWidths[0], espec->LineWidths[1]);
	auto &video = *espec->video;
	video.isOddField = false;
	auto srcPix = sys.mSurfacePix.subView({espec->DisplayRect.x, espec->DisplayRect.y}, {width, espec->DisplayRect.h});
	if(MDFN_IEN_SS::VDP2::InterlaceMode)
	{
		// PERFDIAG diag14: field parity of this drawn frame (LineWidths[1]
		// is only written for odd-field frames; runFrame zeroes both).
		const bool isOddField = espec->LineWidths[1];
		bool bobExtract = sys.compatibilityMode || sys.deinterlaceMode == EmuEx::DeinterlaceMode::Bob; // diag39: Compatibility Mode forces Bob (effective only)
		if(!diag14InRenderFramebuffer)
		{
			(isOddField ? diag14FieldOdd : diag14FieldEven)++;
			if(int(isOddField) == diag14LastDrawnField)
			{
				diag14FieldRepeat++;
				if(!bobExtract)
				{
					// Weave with a repeated parity would composite the
					// other field from at least two guest frames ago
					// (skipped frames never update it): show the current
					// field alone instead of stale horizontal lines.
					bobExtract = true;
					diag14WeaveBob++;
				}
			}
			diag14LastDrawnField = int(isOddField);
		}
		if(bobExtract)
		{
			video.isOddField = isOddField;
			srcPix = video.takeInterlacedFields(srcPix, isOddField);
		}
	}
	else if(!diag14InRenderFramebuffer)
	{
		diag14LastDrawnField = -1; // PERFDIAG diag14
	}
	video.startFrameWithFormat(espec->taskCtx, srcPix);
}

void MDFN_MediaStateAction(StateMem *sm, const unsigned load, const bool data_only)
{
	auto &sys = static_cast<EmuEx::SaturnSystem&>(EmuEx::gSystem());
	auto discId = sys.currentDiscId();
	bool discPresent = discId != -1;
	std::array<DriveMediaStatus, 1> dms
	{
		{{discPresent ? 2u : 0, discPresent ? uint32(discId) : 0, 0}}
	};
	SFORMAT StateRegs[]
	{
		SFVARN(dms.data()->state_idx, dms.size(), sizeof(*dms.data()), dms.data(), "state_idx"),
		SFVARN(dms.data()->media_idx, dms.size(), sizeof(*dms.data()), dms.data(), "media_idx"),
		SFVARN(dms.data()->orientation_idx, dms.size(), sizeof(*dms.data()), dms.data(), "orientation_idx"),
		SFEND
	};
	if(MDFNSS_StateAction(sm, load, data_only, StateRegs, "MDFNDRIVE_00000000", true) && load)
	{
		// Be sure to set media before loading the emulation module state, as setting media
		// may affect what state is saved in the emulation module code, and setting media
		// can also have side effects(that will be undone by the state load).
		if(!dms[0].state_idx)
		{
			sys.setDisc(-1);
		}
		else if(dms[0].media_idx < sys.CDInterfaces.size())
		{
			sys.setDisc(dms[0].media_idx);
		}
	}
}

}
