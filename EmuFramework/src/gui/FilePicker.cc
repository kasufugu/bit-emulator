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

#include <emuframework/FilePicker.hh>
#include <emuframework/EmuApp.hh>
#include <emuframework/StateThumbnail.hh>
import imagine;

namespace EmuEx
{

FilePicker::FilePicker(ViewAttachParams attach,
	FSPicker::Mode mode, NameFilterFunc filter, const Input::Event &e, bool includeArchives):
	FilePicker
	{
		attach, EmuApp::get(attach.appContext()), mode, filter, e, includeArchives
	} {}

FilePicker::FilePicker(ViewAttachParams attach, EmuApp &app,
	FSPicker::Mode mode, NameFilterFunc filter, const Input::Event&, bool includeArchives):
	FSPicker
	{
		attach,
		app.asset(AssetID::arrow),
		mode == FSPicker::Mode::DIR ? app.asset(AssetID::accept) : app.asset(AssetID::close),
		mode == FSPicker::Mode::DIR ?
		FSPicker::FilterFunc{} :
		FSPicker::FilterFunc{[filter, includeArchives](auto &entry)
		{
			if(entry.type() == FS::file_type::directory)
				return true;
			else if(includeArchives && EmuApp::hasArchiveExtension(entry.name()))
				return true;
			else if(filter)
				return filter(entry.name());
			else
				return false;
		}},
		mode
	},
	thumbQuad{attach.rendererTask, {.size = 1}},
	thumbLoadEvent{{.debugLabel = "FilePicker::thumbLoadEvent", .eventLoop = EventLoop::forThread()}, {}}
{
	fileTablePtr = &fileTableView();
	thumbQuad.write(0, {.bounds = WRect{{}, {1, 1}}.as<int16_t>()});
	thumbLoadEvent.setCallback([this]()
	{
		loadVisibleThumbnails();
		postDraw();
	});
	if(app.showHiddenFilesInPicker)
		setShowHiddenFiles(true);
}

std::unique_ptr<FilePicker> FilePicker::forBenchmarking(ViewAttachParams attach, const Input::Event &e, bool singleDir)
{
	auto &app = EmuApp::get(attach.appContext());
	auto mode = singleDir ? FSPicker::Mode::FILE_IN_DIR : FSPicker::Mode::FILE;
	auto picker = std::make_unique<FilePicker>(attach, app, mode, AppMeta::defaultFsFilter, e);
	picker->setPath(app.contentSearchPath, e);
	picker->setOnChangePath(
		[&app](FSPicker &picker, const Input::Event &)
		{
			app.contentSearchPath = picker.path();
		});
	picker->setOnSelectPath(
		[&app](FSPicker &picker, CStringView path, std::string_view displayName, const Input::Event &e)
		{
			app.postMessage("Running benchmark...");
			app.createSystemWithMedia({}, path, displayName, e, {}, picker.attachParams(),
				[&app](const Input::Event &)
				{
					app.runBenchmarkOneShot(app.video);
				});
		});
	return picker;
}

void FilePicker::onShow()
{
	if(didShowLocations)
		return;
	if(showLocationsOnShow ||
		(showLocationsOnEmptyPath && path().empty()))
	{
		// No folder is set (e.g. first run): don't leave the user on a blank
		// "No folder is set" screen or the ROM folder listing, open the
		// location chooser right away. Only once per picker instance so
		// backing out of the chooser doesn't trap the user in a loop.
		didShowLocations = true;
		pushFileLocationsView(appContext().defaultInputEvent());
	}
}

void FilePicker::selectDirectory(ViewAttachParams attach,
	const Input::Event &e, std::string_view currentCustomPath,
	std::function<void(CStringView, std::string_view)> onSelect)
{
	auto &app = EmuApp::get(attach.appContext());
	// Capture the picked folder's display name centrally so every
	// folder setting (Saves/Screenshots/Cheats/Patches/Palettes/
	// Legacy/Sync/DataPath) can label it without querying the SAF
	// provider later or showing "Selected Folder".
	auto rememberingOnSelect =
		[&app, onSelect](CStringView path, std::string_view displayName)
		{
			app.rememberFolderDisplayName(path, displayName);
			onSelect(path, displayName);
		};
	if(app.showSystemDirectoryPicker(rememberingOnSelect))
		return;
	// No system folder picker on this platform: fall back to the
	// in-app browser. A configured custom path opens at that folder
	// for nearby changes; otherwise the File Locations chooser
	// opens immediately instead of the ROM/content folder listing.
	auto picker = std::make_unique<FilePicker>(attach, app, FSPicker::Mode::DIR,
		NameFilterFunc{}, e);
	if(currentCustomPath.size())
	{
		picker->setPath(currentCustomPath, e);
	}
	else
	{
		picker->setPath("", e);
		picker->showLocationsOnShow = true;
	}
	picker->directorySelectCallback = rememberingOnSelect;
	picker->setOnSelectPath(
		[](FSPicker &picker, CStringView path, std::string_view displayName, const Input::Event&)
		{
			auto &filePicker = static_cast<FilePicker&>(picker);
			auto callback = std::move(filePicker.directorySelectCallback);
			picker.popTo();
			picker.dismiss();
			callback(path, displayName);
		});
	app.pushAndShowModalView(std::move(picker), e);
}

void FilePicker::selectSingleFile(ViewAttachParams attach, const Input::Event &e,
	NameFilterFunc filter, bool includeArchives, std::string_view initialDir,
	std::function<bool(CStringView, std::string_view)> onSelect)
{
	auto &app = EmuApp::get(attach.appContext());
	auto validatedOnSelect =
		[&app, filter, includeArchives, onSelect](CStringView path, std::string_view displayName)
		{
			if(filter && !filter(displayName) &&
				!(includeArchives && EmuApp::hasArchiveExtension(displayName)))
			{
				app.postErrorMessage("File doesn't have a valid extension");
				return false;
			}
			return onSelect(path, displayName);
		};
	if(app.showSystemDocumentPicker(
		[validatedOnSelect](CStringView path, std::string_view displayName)
		{
			validatedOnSelect(path, displayName);
		}))
		return;
	// No system document picker: fall back to the in-app browser.
	auto picker = std::make_unique<FilePicker>(attach, app, FSPicker::Mode::FILE,
		filter, e, includeArchives);
	if(initialDir.size())
		picker->setPath(initialDir, e);
	picker->fileSelectCallback = validatedOnSelect;
	picker->setOnSelectPath(
		[](FSPicker &picker, CStringView path, std::string_view displayName, const Input::Event&)
		{
			auto &filePicker = static_cast<FilePicker&>(picker);
			auto callback = std::move(filePicker.fileSelectCallback);
			if(!callback(path, displayName))
				return;
			picker.popTo();
			picker.dismiss();
		});
	app.pushAndShowModalView(std::move(picker), e);
}

bool FilePicker::showingFileTable() const
{
	return &controller.top() == fileTablePtr;
}

std::pair<int, int> FilePicker::visibleRowRange() const
{
	// mirrors the row math in TableView::draw
	auto &table = const_cast<FilePicker*>(this)->fileTableView();
	int rowH = table.cellSize().y;
	int cells = int(dir.size());
	if(rowH <= 0 || !cells)
		return {};
	int start = std::min(table.scrollOffset() / rowH, cells);
	int visible = (table.displayRect().ySize() + rowH - 1) / rowH + 1;
	int end = std::clamp(start + visible, 0, cells);
	return {std::max(start, 0), end};
}

void FilePicker::loadVisibleThumbnails()
{
	if(!showThumbnails || dirListThread.isWorking() || !showingFileTable())
		return;
	auto [start, end] = visibleRowRange();
	int loads = 0;
	for(int i = start; i < end; i++)
	{
		auto &entry = dir[i];
		if(entry.isDir() || thumbCache.contains(entry.path))
			continue;
		if(loads >= maxThumbLoadsPerFrame)
		{
			thumbLoadEvent.notify(); // keep loading a few more next cycle
			break;
		}
		loads++;
		// missing/invalid thumbnails cache as empty textures so unplayed
		// ROMs aren't stat'ed again on every scroll
		thumbCache.emplace(entry.path, ThumbCacheEntry{
			loadContentThumbnail(renderer(), appContext(),
				system().shortSystemName(),
				system().contentDisplayNameForPath(entry.path), entry.path)});
		thumbCacheOrder.push_back(entry.path);
		while(thumbCache.size() > maxCachedThumbs)
		{
			thumbCache.erase(thumbCacheOrder.front());
			thumbCacheOrder.pop_front();
		}
	}
}

void FilePicker::prepareDraw()
{
	FSPicker::prepareDraw();
	loadVisibleThumbnails();
}

void FilePicker::draw(Gfx::RendererCommands &__restrict__ cmds, ViewDrawParams p) const
{
	FSPicker::draw(cmds, p);
	if(!showThumbnails || dirListThread.isWorking() || !showingFileTable() || dir.empty())
		return;
	auto &table = const_cast<FilePicker*>(this)->fileTableView();
	int rowH = table.cellSize().y;
	if(rowH <= 0)
		return;
	auto [start, end] = visibleRowRange();
	// FSPicker's rows are plain TextMenuItems (imagine side), so thumbnails
	// are overlaid at the right edge of each row instead of shifting text
	auto visibleRect = table.viewRect() + WindowRect{{}, {0, table.displayRect().y2 - table.viewRect().y2}};
	cmds.setClipRect(renderer().makeClipRect(window(), visibleRect));
	cmds.setClipTest(true);
	auto &basicEffect = cmds.basicEffect();
	cmds.setColor(Gfx::ColorName::WHITE);
	cmds.setVertexArray(thumbQuad);
	int xIndent = manager().tableXIndentPx;
	int y = table.viewRect().yPos(LT2DO) - table.scrollOffset() % rowH;
	// rows above the first visible one only affect the y start
	y -= (table.scrollOffset() / rowH - start) * rowH;
	bool hasUncachedRows = false;
	for(int i = start; i < end; i++, y += rowH)
	{
		auto &entry = dir[i];
		if(entry.isDir())
			continue;
		auto it = thumbCache.find(entry.path);
		if(it == thumbCache.end())
		{
			hasUncachedRows = true;
			continue;
		}
		if(!it->second.tex)
			continue;
		auto texSize = it->second.tex.size(0);
		if(texSize.x <= 0 || texSize.y <= 0)
			continue;
		int pad = std::max(2, rowH / 12);
		int dispH = rowH - pad * 2;
		int dispW = texSize.x * dispH / texSize.y;
		int maxW = rowH * 3 / 2;
		if(dispW > maxW)
		{
			dispW = maxW;
			dispH = texSize.y * dispW / texSize.x;
		}
		// WRect's two-point constructor takes corners, not pos+size,
		// so build the rect with makeWindowRectRel like TableView does
		auto rect = makeWindowRectRel(
			{table.viewRect().x2 - xIndent - dispW, y + (rowH - dispH) / 2}, {dispW, dispH});
		basicEffect.setModelView(cmds, Gfx::Mat4::makeTranslateScale(rect));
		basicEffect.drawSprite(cmds, 0, it->second.tex);
	}
	basicEffect.setModelView(cmds, Gfx::Mat4::ident());
	cmds.setClipTest(false);
	if(hasUncachedRows)
		const_cast<FilePicker*>(this)->thumbLoadEvent.notify();
}

std::unique_ptr<FilePicker> FilePicker::forLoading(ViewAttachParams attach, const Input::Event &e,
	bool singleDir, EmuSystemCreateParams params)
{
	auto &app = EmuApp::get(attach.appContext());
	auto mode = singleDir ? FSPicker::Mode::FILE_IN_DIR : FSPicker::Mode::FILE;
	auto picker = std::make_unique<FilePicker>(attach, app, mode, AppMeta::defaultFsFilter, e);
	picker->showLocationsOnEmptyPath = true;
	picker->showThumbnails = true;
	picker->setPath(app.contentSearchPath, e);
	picker->setOnChangePath(
		[&app](FSPicker &picker, const Input::Event &)
		{
			app.contentSearchPath = picker.path();
		});
	picker->setOnSelectPath(
		[=, &app](FSPicker &picker, CStringView path, std::string_view displayName, const Input::Event &e)
		{
			app.onSelectFileFromPicker({}, path, displayName, e, params, picker.attachParams());
		});
	return picker;
}

std::unique_ptr<FilePicker> FilePicker::forMediaChange(ViewAttachParams attach, const Input::Event &e,
	NameFilterFunc filter, FSPicker::OnSelectPathDelegate onSelect, bool singleDir)
{
	auto &app = EmuApp::get(attach.appContext());
	auto mode = singleDir ? FSPicker::Mode::FILE_IN_DIR : FSPicker::Mode::FILE;
	auto picker = std::make_unique<FilePicker>(attach, mode, filter, e);
	picker->setPath(app.system().contentDirectory(), e);
	picker->setOnSelectPath(onSelect);
	return picker;
}

std::unique_ptr<FilePicker> FilePicker::forMediaCreation(ViewAttachParams attach, const Input::Event &e)
{
	auto &app = EmuApp::get(attach.appContext());
	auto mode = FSPicker::Mode::DIR;
	auto picker = std::make_unique<FilePicker>(attach, app, mode, NameFilterFunc{}, e);
	picker->setPath(app.contentSearchPath, e);
	return picker;
}

std::unique_ptr<FilePicker> FilePicker::forMediaCreation(ViewAttachParams attach)
{
	return forMediaCreation(attach, attach.appContext().defaultInputEvent());
}

}
