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

#include <emuframework/FilePathOptionView.hh>
#include <emuframework/FilePicker.hh>
#include <emuframework/UserPathSelectView.hh>
#include <emuframework/BackupFolder.hh>
#include <emuframework/PromoDialogs.hh>
import pathUtils;
import imagine;
import std;

namespace EmuEx
{

constexpr SystemLogger log{"FilePathOptionView"};

static FS::FileString savePathStrToDisplayName(ApplicationContext ctx, std::string_view savePathStr)
{
	if(savePathStr.empty() ||
		savePathStr == optionSavePathDefaultToken)
		return "App Folder";
	if(savePathStr == optionSavePathContentToken)
		return "Content Folder";
	if(auto name = EmuApp::get(ctx).folderDisplayName(savePathStr); name.size())
		return FS::FileString{name};
	return localPathDisplayName(savePathStr);
}

static auto savesMenuName(ApplicationContext ctx, std::string_view savePath)
{
	return std::format("Saves: {}", savePathStrToDisplayName(ctx, savePath));
}

static auto screenshotsMenuName(ApplicationContext ctx, std::string_view userPath)
{
	return std::format("Screenshots: {}", userPathToDisplayName(ctx, userPath));
}

// Display name captured at pick time (stored in config); deriving
// it from the URI only works for path-like providers and querying
// the provider here can stall the main thread for seconds.
static auto backupFolderName(std::string_view backupPath, std::string_view displayName)
{
	if(displayName.size())
		return std::string{displayName};
	return std::string{localPathDisplayName(backupPath)};
}

static auto backupSavesFolderName(ApplicationContext ctx, const EmuSystem &system)
{
	if(system.userSaveDirectory() == optionSavePathContentToken)
		// Same As Content: manual backup/restore covers every
		// Library / Recent game's ROM folder, not just the
		// loaded game's
		return std::string{"Content Folders (Library)"};
	return std::string{savePathStrToDisplayName(ctx, system.userSaveDirectory())};
}

static auto backupMenuName(ApplicationContext, std::string_view backupPath,
	std::string_view displayName)
{
	if(backupPath.empty())
		return std::string{"Backup Folder: Not Set"};
	return std::format("Backup Folder: {}", backupFolderName(backupPath, displayName));
}

FilePathOptionView::FilePathOptionView(ViewAttachParams attach, bool customMenu):
	TableView{"File Path Options", attach, item},
	savePath
	{
		savesMenuName(appContext(), system().userSaveDirectory()), attach,
		[this](const Input::Event &e)
		{
			auto multiChoiceView = makeViewWithName<TextTableView>("Saves", 4);
			auto *savesView = multiChoiceView.get();
			multiChoiceView->appendItem("Select Folder",
				[this, savesView](const Input::Event &e)
				{
					auto userSavePath = system().userSaveDirectory();
					// Only the system folder picker opens, with no
					// view pushed underneath it.
					FilePicker::selectDirectory(attachParams(), e,
						userSavePath.size() &&
						userSavePath != optionSavePathDefaultToken &&
						userSavePath != optionSavePathContentToken ?
						std::string_view{userSavePath} : std::string_view{},
						[this, savesView](CStringView path, std::string_view displayName)
						{
							if(!hasWriteAccessToDir(path))
							{
								app().postErrorMessage("This folder lacks write access");
								return;
							}
							system().setUserSaveDirectory(path);
							onSavePathChange(path);
							savesView->item(3).compile(std::format("Current Folder: {}",
								displayName.size() ? std::string{displayName} :
								std::string{savePathStrToDisplayName(appContext(), path)}));
						});
				});
			multiChoiceView->appendItem("Same As Content",
				[this](View &view)
				{
					system().setUserSaveDirectory(optionSavePathContentToken);
					onSavePathChange(optionSavePathContentToken);
					view.dismiss();
				});
			multiChoiceView->appendItem("App Folder",
				[this](View &view)
				{
					system().setUserSaveDirectory(optionSavePathDefaultToken);
					onSavePathChange(optionSavePathDefaultToken);
					view.dismiss();
				});
			// Legacy Game Data Folder entry removed 2026-12-17 (user
			// request). Kept under #if 0 so it can be restored by
			// removing the guards and bumping the Saves item count
			// back to 5 (Current Folder index 3 -> 4). A previously
			// saved legacy folder path is just a custom save path
			// and keeps working without this entry.
#if 0
			multiChoiceView->appendItem("Legacy Game Data Folder",
				[this, savesView](View&, const Input::Event &e)
				{
					pushAndShowModal(makeView<YesNoAlertView>(
						std::format("Please select the \"Game Data/{}\" folder from an old version of the app to use its existing saves "
							"and convert it to a regular save path (this is only needed once)", system().shortSystemName()),
						YesNoAlertView::Delegates
						{
							.onYes = [this, savesView](const Input::Event &e)
							{
								FilePicker::selectDirectory(attachParams(), e, {},
									[this, savesView](CStringView path, std::string_view displayName)
									{
										auto ctx = appContext();
										if(!hasWriteAccessToDir(path))
										{
											app().postErrorMessage("This folder lacks write access");
											return;
										}
										// displayName comes with the pick result;
										// only query the provider when the
										// fallback browser supplied none
										auto folderName = displayName.size() ?
											std::string{displayName} :
											std::string{ctx.fileUriDisplayName(path)};
										if(folderName != system().shortSystemName())
										{
											app().postErrorMessage(std::format("Please select the {} folder", system().shortSystemName()));
											return;
										}
										EmuApp::updateLegacySavePath(ctx, path);
										system().setUserSaveDirectory(path);
										onSavePathChange(path);
										savesView->item(4).compile(std::format("Current Folder: {}",
											savePathStrToDisplayName(appContext(), path)));
									});
							}
						}), e);
				});
#endif
			multiChoiceView->appendItem(
				std::format("Current Folder: {}", savePathStrToDisplayName(appContext(), system().userSaveDirectory())),
				[]() {});
			pushAndShow(std::move(multiChoiceView), e);
			postDraw();
		}
	},
	screenshotPath
	{
		screenshotsMenuName(appContext(), app().userScreenshotPath), attach,
		[this](const Input::Event &e)
		{
			auto view = makeViewWithName<UserPathSelectView>("Screenshots", app().screenshotDirectory(),
				[this](CStringView path)
				{
					log.info("set screenshots path:{}", path);
					app().userScreenshotPath = path;
					screenshotPath.compile(screenshotsMenuName(appContext(), path));
				});
			view->setCustomDir(app().userScreenshotPath);
			pushAndShow(std::move(view), e);
		}
	}
{
	if(!customMenu)
	{
		loadStockItems();
	}
}

BackupOptionView::BackupOptionView(ViewAttachParams attach):
	TableView{"Backup", attach, item},
	backupPath
	{
		backupMenuName(appContext(), app().backupFolderPath, app().backupFolderDisplayName), attach,
		[this](const Input::Event &e)
		{
			// Same shape as the Cheats/Saves folder screens: an
			// intermediate screen first, and the system folder picker
			// only opens from "Select Folder". No "Same As ..." items
			// here; the current folder is shown for reference.
			auto multiChoiceView = makeViewWithName<TextTableView>("Backup Folder", 2);
			auto *backupView = multiChoiceView.get();
			multiChoiceView->appendItem("Select Folder",
				[this, backupView](const Input::Event &e)
				{
					// Open only the system folder picker (Storage
					// Access Framework; permission is persisted by
					// BaseActivity via takePersistableUriPermission),
					// with no view pushed underneath it. Selection
					// and cancel both land back on this screen.
					FilePicker::selectDirectory(attachParams(), e,
						app().backupFolderPath,
						[this, backupView](CStringView path, std::string_view displayName)
						{
							if(!hasWriteAccessToDir(path))
							{
								app().postErrorMessage("This folder lacks write access");
								return;
							}
							log.info("set backup folder:{}", path);
							app().backupFolderPath = path;
							// Remember the folder name from the pick
							// result so labels never query the
							// provider or show a document ID
							app().backupFolderDisplayName = displayName;
							app().backupFolderRemoteRootCache.clear();
							backupPath.compile(backupMenuName(appContext(), path, displayName));
							backupView->item(1).compile(std::format("Current Folder: {}",
								backupFolderName(path, displayName)));
						});
				});
			multiChoiceView->appendItem(
				app().backupFolderPath.empty() ?
					std::string{"Current Folder: Not Set"} :
					std::format("Current Folder: {}", backupFolderName(app().backupFolderPath, app().backupFolderDisplayName)),
				[]() {});
			pushAndShow(std::move(multiChoiceView), e);
			postDraw();
		}
	},
	backupNow
	{
		"Back Up Now", attach,
		[this](const Input::Event &e)
		{
			app().startManualBackup(e, BackupDirection::Backup);
		}
	},
	restoreNow
	{
		"Restore", attach,
		[this](const Input::Event &e)
		{
			app().startManualBackup(e, BackupDirection::Restore);
		}
	},
	// Pro-only: the free package lists it labelled Pro (so the
	// feature is discoverable) but turning it on only shows a
	// message and leaves it Off, like BitN64's 2x/4x resolution.
	// Manual Back Up Now / Restore above stay free in both.
	autoBackup
	{
		isProAppPackage() ? "Auto Backup" : "Auto Backup (Pro)", attach,
		app().autoBackup,
		[this](BoolMenuItem &item)
		{
			if(!app().autoBackup && !isProAppPackage())
			{
				showProFeatureDialog(app(), attachParams(), "Auto Backup");
				return;
			}
			app().autoBackup = item.flipBoolValue(*this);
		}
	},
	// Display-only: shows which local folder backup/restore reads
	// and writes, so it is clear where restored files land (and
	// which folder to delete from when testing restore).
	savesFolderInfo
	{
		std::format("Saves Folder: {}",
			backupSavesFolderName(appContext(), system())),
		attach, []() {}
	}
{
	item.emplace_back(&backupPath);
	item.emplace_back(&backupNow);
	item.emplace_back(&restoreNow);
	item.emplace_back(&autoBackup);
	item.emplace_back(&savesFolderInfo);
}

void FilePathOptionView::loadStockItems()
{
	// No Backup entry here: Backup lives on the main menu
	// (2026-12-17) and opens BackupOptionView directly, so a
	// second entry under File Paths would just duplicate it.
	loadPathItems();
}

void FilePathOptionView::loadPathItems()
{
	item.emplace_back(&savePath);
	item.emplace_back(&screenshotPath);
}

void FilePathOptionView::onSavePathChange(std::string_view path)
{
	if(path == optionSavePathDefaultToken)
	{
		app().postMessage(4, false, std::format("App Folder:\n{}", system().fallbackSaveDirectory()));
	}
	savePath.compile(savesMenuName(appContext(), path));
}

}
