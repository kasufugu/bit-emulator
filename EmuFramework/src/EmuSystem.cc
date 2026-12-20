/*  This file is part of EmuFramework.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with EmuFramework.  If not, see <http://www.gnu.org/licenses/> */

#include <emuframework/EmuSystem.hh>
#include <emuframework/EmuApp.hh>
#include <emuframework/BackupFolder.hh>
import pathUtils;
import imagine;

namespace EmuEx
{

using namespace IG;

constexpr SystemLogger log{"EmuSystem"};

bool EmuSystem::stateExists(int slot) const
{
	return appContext().fileUriExists(statePath(slot));
}

std::string_view EmuSystem::stateSlotName(int slot)
{
	assume(slot >= 0 && slot < 10);
	static constexpr std::string_view str[]{"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"};
	return str[slot];
}

bool EmuApp::shouldOverwriteExistingState() const
{
	return !confirmOverwriteState || !system().stateExists(stateSlot());
}

void EmuSystem::loadState(EmuApp &app, CStringView uri)
{
	auto file = appContext().openFileUri(uri, {.accessHint = IOAccessHint::All});
	readState(app, file.buffer(IOBufferMode::Release));
}

void EmuSystem::saveState(CStringView uri)
{
	auto file = appContext().openFileUri(uri, OpenFlags::newFile());
	file.write(saveState().span());
}

DynArray<uint8_t> EmuSystem::saveState()
{
	auto stateArr = dynArrayForOverwrite<uint8_t>(stateSize());
	stateArr.trim(writeState(stateArr));
	return stateArr;
}

DynArray<uint8_t> EmuSystem::uncompressGzipState(std::span<uint8_t> buff, size_t expectedSize)
{
	assume(hasGzipHeader(buff));
	auto uncompSize = gzipUncompressedSize(buff);
	if(expectedSize && expectedSize != uncompSize)
		throw std::runtime_error("Invalid state size from header");
	auto uncompArr = dynArrayForOverwrite<uint8_t>(uncompSize);
	auto size = uncompressGzip(uncompArr, buff);
	if(!size)
		throw std::runtime_error("Error uncompressing state");
	if(expectedSize && size != expectedSize)
		throw std::runtime_error("Invalid state size");
	return uncompArr;
}

void EmuSystem::setupContentUriPaths(CStringView uri, std::string_view displayName)
{
	contentFileName_ = displayName;
	contentName_ = withoutDotExtension(contentFileName_);
	contentLocation_ = uri;
	contentDirectory_ = FS::dirnameUri(uri);
	updateContentSaveDirectory();
}

void EmuSystem::setupContentFilePaths(CStringView filePath, std::string_view displayName)
{
	contentFileName_ = displayName;
	contentName_ = withoutDotExtension(contentFileName_);
	// find the realpath of the dirname portion separately in case the file is a symlink
	auto fileDir = FS::dirname(filePath);
	if(fileDir == ".")
	{
		// non-absolute path like bundled content name, don't set a content directory
		contentLocation_ = filePath;
	}
	else if(FS::PathStringArray realPath;
		!realpath(fileDir.data(), realPath.data()))
	{
		log.error("error in realpath() while setting content directory");
		contentDirectory_ = fileDir;
		contentLocation_ = filePath;
	}
	else
	{
		contentDirectory_ = realPath.data();
		contentLocation_ = FS::pathString(contentDirectory_, contentFileName_);
		log.info("set content directory:{}", contentDirectory_);
	}
	updateContentSaveDirectory();
}

void EmuSystem::updateContentSaveDirectory()
{
	if(contentName_.empty())
		return;
	if(userSaveDirectory_ == optionSavePathContentToken)
	{
		// explicit Same As Content: saves next to the ROM
		contentSaveDirectory_ = contentDirectory_.size() ?
			contentDirectory_ : fallbackSaveDirectory(true);
	}
	else if(userSaveDirectory_.empty() ||
		userSaveDirectory_ == optionSavePathDefaultToken)
	{
		// default: the app folder, same for every launch route
		// (Library / Recent / Open Content)
		contentSaveDirectory_ = fallbackSaveDirectory(true);
	}
	else
		contentSaveDirectory_ = userSaveDirectory_;
	log.info("updated content save path:{}", contentSaveDirectory_);
}

FS::PathString EmuSystem::fallbackSaveDirectory(bool create)
{
	try
	{
		if(create)
			return FS::createDirectorySegments(appContext().storagePath(), "EmuEx", shortSystemName(), "saves");
		else
			return FS::pathString(appContext().storagePath(), "EmuEx", shortSystemName(), "saves");
	}
	catch(...)
	{
		log.error("error making fallback save dir");
		return {};
	}
}

void EmuSystem::clearGamePaths()
{
	contentName_ = {};
	contentDisplayName_ = {};
	contentFileName_ = {};
	contentDirectory_ = {};
	contentLocation_ = {};
	contentSaveDirectory_ = {};
}

FS::PathString EmuSystem::contentSavePath(std::string_view name) const
{
	assume(!contentName_.empty());
	return FS::uriString(contentSaveDirectory(), name);
}

FS::PathString EmuSystem::contentSaveFilePath(std::string_view ext) const
{
	assume(!contentName_.empty());
	return FS::uriString(contentSaveDirectory(), contentNameExt(ext));
}

void EmuSystem::setUserSaveDirectory(CStringView path)
{
	log.info("set user save path:{}", path);
	userSaveDirectory_ = path;
	updateContentSaveDirectory();
	savePathChanged();
}

FS::FileString EmuSystem::stateFilename(std::string_view name) const
{
	FS::FileString filename{name};
	filename += stateFilenameExt();
	return filename;
}

FS::PathString EmuSystem::statePath(std::string_view filename, std::string_view basePath) const
{
	return FS::uriString(basePath, filename);
}

FS::PathString EmuSystem::statePath(std::string_view filename) const
{
	return statePath(filename, contentSaveDirectory());
}

FS::PathString EmuSystem::statePath(int slot, std::string_view path) const
{
	return statePath(stateFilename(slot), path);
}

FS::PathString EmuSystem::statePath(int slot) const
{
	return statePath(slot, contentSaveDirectory());
}

FS::PathString EmuSystem::userPath(std::string_view userDir, std::string_view filename) const
{
	return FS::uriString(userPath(userDir), filename);
}

FS::PathString EmuSystem::userPath(std::string_view userDir) const
{
	if(userDir.size())
	{
		if(userDir == optionUserPathContentToken)
			return contentDirectory();
		else
			return FS::PathString{userDir};
	}
	else
	{
		return contentSaveDirectory();
	}
}

FS::PathString EmuSystem::userFilePath(std::string_view userDir, std::string_view ext) const
{
	assume(!contentName_.empty());
	return userPath(userDir, contentNameExt(ext));
}

void EmuSystem::closeRuntimeSystem(EmuApp &app)
{
	if(hasContent())
	{
		app.video.clear();
		app.audio.flush();
		app.autosaveManager.save();
		app.saveSessionOptions();
		log.info("closing game:{}", contentName_);
		flushBackupMemory(app);
		closeSystem();
		app.autosaveManager.cancelTimer();
		app.rewindManager.clear();
		state = State::OFF;
	}
	clearGamePaths();
}

bool EmuSystem::hasContent() const
{
	return contentName_.size();
}

void EmuSystem::resetFrameTiming()
{
	timing.reset();
}

void EmuSystem::pause(EmuApp &app)
{
	if(isActive())
		state = State::PAUSED;
	app.audio.stop();
	app.autosaveManager.pauseTimer();
	app.rewindManager.pauseTimer();
	onStop();
}

void EmuSystem::start(EmuApp &app)
{
	state = State::ACTIVE;
	if(AppMeta::inputHasKeyboard)
		app.defaultVController().keyboard().setShiftActive(false);
	clearInputBuffers();
	resetFrameTiming();
	onStart();
	app.startAudio();
	app.autosaveManager.startTimer();
	if(AppMeta::stateSizeChangesAtRuntime && app.rewindManager.maxStates)
	{
		auto newStateSize = stateSize();
		if(newStateSize != app.rewindManager.stateSize)
			app.rewindManager.reset(newStateSize);
	}
	app.rewindManager.startTimer();
}

SteadyClockDuration EmuSystem::benchmark(EmuVideo& video)
{
	auto before = SteadyClock::now();
	for(auto _: iotaCount(180))
	{
		runFrame({}, &video, nullptr);
	}
	return SteadyClock::now() - before;
}

void EmuSystem::configFrameRate(int outputRate, FrameDuration outputFrameDuration)
{
	if(!hasContent())
		return;
	if(frameRateMultiplier == 1.)
	{
		configAudioRate(outputFrameDuration, outputRate);
		audioFramesPerVideoFrameFloat = outputRate * duration_cast<FloatSeconds>(outputFrameDuration).count();
		audioFramesPerVideoFrame = std::ceil(audioFramesPerVideoFrameFloat);
		currentAudioFramesPerVideoFrame = audioFramesPerVideoFrameFloat;
	}
	timing.setFrameDuration(outputFrameDuration);
}

void EmuSystem::onFrameRateChanged()
{
	log.info("frame rate changed:{}", scaledFrameRate().hz());
	EmuApp::get(appContext()).updateFrameRate();
}

double EmuSystem::audioMixRate(int outputRate, FrameRate inputFrameRate, FrameRate outputFrameRate)
{
	assume(outputRate > 0);
	assume(inputFrameRate.hz() > 0);
	assume(outputFrameRate.hz() > 0);
	return (inputFrameRate.hz() / outputFrameRate.hz()) * outputRate;
}

int EmuSystem::updateAudioFramesPerVideoFrame()
{
	assume(currentAudioFramesPerVideoFrame < audioFramesPerVideoFrameFloat + 1.);
	double wholeFrames;
	currentAudioFramesPerVideoFrame = std::modf(currentAudioFramesPerVideoFrame, &wholeFrames) + audioFramesPerVideoFrameFloat;
	return wholeFrames;
}

[[gnu::weak]] FS::PathString EmuSystem::willLoadContentFromPath(std::string_view, std::string_view)
{
	return {};
}

void EmuSystem::closeAndSetupNew(CStringView path, std::string_view displayName)
{
	auto &app = EmuApp::get(appContext());
	closeRuntimeSystem(app);
	if(!isUri(path))
		setupContentFilePaths(path, displayName);
	else
		setupContentUriPaths(path, displayName);
	log.info("set content name:{} location:{}", contentName_, contentLocation_);
	// Startup save adoption, before the core reads anything, so
	// the two locations never grow independently. Source copies
	// are kept as leftovers, but the destination file always
	// wins while it exists. Default/App Folder: existing saves
	// next to the ROM (from before the app-folder default) are
	// adopted into the app folder; files already in the app
	// folder win and are never overwritten by the older
	// ROM-folder copy. Explicit Same As Content: saves restored
	// into the app folder (Restore before this game was in the
	// Library) are adopted next to the ROM instead. A
	// user-picked saves folder is left alone.
	if(contentDirectory_.size())
	{
		if(userSaveDirectory_ == optionSavePathContentToken)
			adoptSavesFrom(appContext(), contentName_,
				std::string{fallbackSaveDirectory(false)},
				std::string{contentDirectory_},
				stateFilenameExt());
		else if(userSaveDirectory_.empty() ||
			userSaveDirectory_ == optionSavePathDefaultToken)
			adoptSavesFrom(appContext(), contentName_,
				std::string{contentDirectory_},
				std::string{fallbackSaveDirectory(true)},
				stateFilenameExt());
	}
	app.loadSessionOptions();
}

void EmuSystem::createWithMedia(IO io, CStringView path, std::string_view displayName,
	EmuSystemCreateParams params, OnLoadProgressDelegate onLoadProgress)
{
	if(io)
		loadContentFromFile(std::move(io), path, displayName, params, onLoadProgress);
	else
		loadContentFromPath(path, displayName, params, onLoadProgress);
}

void EmuSystem::loadContentFromPath(CStringView pathStr, std::string_view displayNameStr, EmuSystemCreateParams params, OnLoadProgressDelegate onLoadProgress)
{
	FS::PathString path;
	FS::FileString displayName;
	if(auto altPath = willLoadContentFromPath(pathStr, displayName);
		altPath.size() && appContext().fileUriExists(altPath))
	{
		log.info("loading {} instead of {}", altPath, pathStr);
		path = altPath;
		displayName = appContext().fileUriDisplayName(altPath);
	}
	else
	{
		path = pathStr;
		displayName = displayNameStr;
	}
	if(!AppMeta::handlesGenericIO)
	{
		closeAndSetupNew(path, displayName);
		IO nullIO{};
		loadContent(nullIO, params, onLoadProgress);
		return;
	}
	log.info("load from {}:{}", isUri(path) ? "uri" : "path", path);
	loadContentFromFile(appContext().openFileUri(path, {.accessHint = IOAccessHint::Sequential}),
		path, displayName, params, onLoadProgress);
}

void EmuSystem::loadContentFromFile(IO file, CStringView path, std::string_view displayName, EmuSystemCreateParams params, OnLoadProgressDelegate onLoadProgress)
{
	if(!AppMeta::handlesArchiveFiles && EmuApp::hasArchiveExtension(displayName))
	{
		IO io{};
		FS::FileString originalName{};
		for(auto &entry : FS::ArchiveIterator{std::move(file)})
		{
			if(entry.type() == FS::file_type::directory)
			{
				continue;
			}
			auto name = entry.name();
			log.info("archive file entry:{}", name);
			if(AppMeta::defaultFsFilter(name))
			{
				originalName = name;
				io = std::move(entry);
				break;
			}
		}
		if(!io)
		{
			throw std::runtime_error("No recognized file extensions in archive");
		}
		closeAndSetupNew(path, displayName);
		contentFileName_ = originalName;
		loadContent(io, params, onLoadProgress);
	}
	else
	{
		closeAndSetupNew(path, displayName);
		loadContent(file, params, onLoadProgress);
	}
}

void EmuSystem::throwFileReadError()
{
	throw std::runtime_error("Error reading file");
}

void EmuSystem::throwFileWriteError()
{
	throw std::runtime_error("Error writing file");
}

void EmuSystem::throwMissingContentDirError()
{
	throw std::runtime_error("This content must be opened with a folder, \"Browse For File\" isn't supported");
}

FS::PathString EmuSystem::contentDirectory(std::string_view name) const
{
	return FS::uriString(contentDirectory(), name);
}

FS::PathString EmuSystem::contentFilePath(std::string_view ext) const
{
	assume(!contentName_.empty());
	return contentDirectory(contentNameExt(ext));
}

std::string EmuSystem::contentDisplayName() const
{
	if(contentDisplayName_.size())
		return contentDisplayName_;
	return std::string{contentName_};
}

FS::FileString EmuSystem::contentFileName() const
{
	assume(contentFileName_.size());
	return contentFileName_;
}

void EmuSystem::setContentDisplayName(std::string_view name)
{
	log.info("set content display name:{}", name);
	contentDisplayName_ = name;
}

FS::FileString EmuSystem::contentDisplayNameForPathDefaultImpl(CStringView path) const
{
	return FS::FileString{withoutDotExtension(appContext().fileUriDisplayName(path))};
}

void EmuSystem::setInitialLoadPath(CStringView path)
{
	assume(contentName_.empty());
	if(!path)
		return;
	contentLocation_ = path;
}

char EmuSystem::saveSlotChar(int slot) const
{
	switch(slot)
	{
		case -1: return 'a';
		case 0 ... 9: return '0' + slot;
		default: unreachable();
	}
}

char EmuSystem::saveSlotCharUpper(int slot) const
{
	switch(slot)
	{
		case -1: return 'A';
		case 0 ... 9: return '0' + slot;
		default: unreachable();
	}
}

void EmuSystem::sessionOptionSet()
{
	if(!hasContent())
		return;
	sessionOptionsSet = true;
}

void EmuSystem::flushBackupMemory(EmuApp &app, BackupMemoryDirtyFlags flags)
{
	onFlushBackupMemory(app, flags);
	backupMemoryDirtyFlags = 0;
	backupMemoryCounter = 0;
}

void EmuSystem::onBackupMemoryWritten(BackupMemoryDirtyFlags flags)
{
	backupMemoryDirtyFlags |= flags;
	backupMemoryCounter = 127;
}

bool EmuSystem::updateBackupMemoryCounter()
{
	if(backupMemoryCounter) [[unlikely]]
	{
		backupMemoryCounter--;
		if(!backupMemoryCounter)
		{
			flushBackupMemory(EmuApp::get(appContext()), backupMemoryDirtyFlags);
			return true;
		}
	}
	return false;
}

FileIO EmuSystem::openStaticBackupMemoryFile(CStringView uri, size_t size, uint8_t initValue) const
{
	if(!size) [[unlikely]]
		return {};
	auto file = appContext().openFileUri(uri, OpenFlags::testCreateFile());
	if(!file) [[unlikely]]
		return {};
	auto fileSize = file.size();
	if(fileSize != size)
		file.truncate(size);
	// size is static so try to use a mapped file for writing
	bool isMapped = file.tryMap(OpenFlags::createFile());
	if(initValue && fileSize < size)
	{
		if(isMapped)
		{
			auto buff = file.map();
			std::fill(&buff[fileSize], &buff[size], initValue);
		}
		else
		{
			size_t fillSize = size - fileSize;
			uint8_t fillBuff[fillSize];
			std::memset(fillBuff, initValue, fillSize);
			log.info("padding {} bytes at offset {} with value:{:X}", fillSize, fileSize, initValue);
			file.write(fillBuff, fillSize, fileSize);
		}
	}
	return file;
}

void EmuSystem::runFrames(EmuSystemTaskContext taskCtx, EmuVideo *video, EmuAudio *audio, int frames)
{
	skipFrames(taskCtx, frames - 1, audio);
	runFrame(taskCtx, video, audio);
	updateBackupMemoryCounter();
}

void EmuSystem::skipFrames(EmuSystemTaskContext taskCtx, int frames, EmuAudio *audio)
{
	assume(hasContent());
	for(auto _: iotaCount(frames))
	{
		runFrame(taskCtx, nullptr, audio);
	}
}

bool EmuSystem::skipForwardFrames(EmuSystemTaskContext taskCtx, int frames)
{
	for(auto i: iotaCount(frames))
	{
		skipFrames(taskCtx, 1, nullptr);
		if(!shouldFastForward())
		{
			log.info("skip-forward ended early after {} frame(s)", i);
			return false;
		}
	}
	return true;
}

EmuSystem &gSystem() { return gApp().system(); }

}
