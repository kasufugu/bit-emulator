#pragma once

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

#include <emuframework/EmuAppHelper.hh>
#include <emuframework/RecentContent.hh>
#include <emuframework/LibraryContent.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/base/CustomEvent.hh>
#include <imagine/base/Timer.hh>
#include <imagine/gfx/GfxText.hh>
#include <imagine/gfx/Quads.hh>
#include <imagine/gfx/Texture.hh>
#include <imagine/gui/ScrollView.hh>
#include <imagine/thread/WorkThread.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#endif

namespace EmuEx
{

using namespace IG;

// Recent Content / Library as a thumbnail grid (or list).
//
// The two modes share the layout, customization settings and
// rendering; only the entry source differs (recent history vs the
// scanned library) plus the Library-only header actions (add /
// search / favorites filter), the collection chip row and
// empty-state scan buttons. In both modes a tap launches the game
// and a long-press opens the entry menu (Favorite / Collections /
// Rename / Change Cover / Remove; Favorite and Remove are free,
// the rest Pro-only, Remove only drops the list entry and keeps
// the content file). Favorites, custom display names, covers and
// collection memberships are per-game metadata shared by both
// modes; the chip row itself is Library-only.
//
// Entries (path + name) are all kept in memory, but cell drawables
// (name text, initial letter, thumbnail) live in a virtualized pool
// covering only the visible rows plus two buffer rows on each side,
// so a 1000-entry library opens and scrolls without building 1000
// text textures. Name compilation and thumbnail loading are budgeted
// per frame, off-screen work is dropped instead of queued, and
// thumbnails stay as placeholders while scrolling fast.
class RecentContentView : public ScrollView, public EmuAppHelper
{
public:
	enum class Mode { Recent, Library };

	RecentContentView(ViewAttachParams attach, RecentContent &,
		Mode mode = Mode::Recent);
	~RecentContentView();

	void place() override;
	void prepareDraw() override;
	void draw(Gfx::RendererCommands &__restrict__, ViewDrawParams p = {}) const override;
	bool inputEvent(const Input::Event&, ViewInputEventParams p = {}) override;
	void clearSelection() override;
	void onShow() override;
	void onHide() override;
	void onAddedToController(ViewController *, const Input::Event &) override;
	void setFocus(bool focused) override;
	std::u16string_view name() const override
	{
		return mode == Mode::Library ? u"Library" : u"Recent Content";
	}

	// re-read customization settings and rebuild the layout;
	// called after returning from the customize screen
	void refreshSettings();

private:
	struct Entry
	{
		FS::PathString path;
		FS::FileString name; // original content name (metadata key)
		std::string displayName; // custom name, empty = use name
		std::u16string name16; // display name for drawing
		std::u16string lowerName16; // lowercased display name
		std::u16string lowerOrigName16; // lowercased original name
		bool favorite{};
		bool hasCover{};
		bool coverFill{};
		std::vector<std::string> collections; // Pro; empty in free
	};

	// One chip in the Library collection row: "All", one per
	// collection, then "+ New Collection" ("(Pro)" in free).
	struct Chip
	{
		enum class Kind { All, Collection, Plus };
		Kind kind{};
		std::string name; // collection name (Kind::Collection)
		std::unique_ptr<Gfx::Text> text;
		int x{}; // content-space left edge (before chip scroll)
		int w{};
	};

	// Drawables for one display index, created on demand for the
	// visible window and destroyed when it scrolls out of it.
	struct Cell
	{
		Cell(ViewAttachParams attach, const Entry &entry);

		Gfx::Text nameText;
		Gfx::Text initialText;
		Gfx::Texture thumb;
		Gfx::ITexQuads thumbQuad;
		WSize thumbDisplaySize{};
		bool coverFill{}; // crop the cover to fill the 4:3 frame
		uint8_t thumbState{}; // 0 = not loaded, 1 = loaded, 2 = missing
		bool nameCompiled{};
		bool initialCompiled{};
	};

	Mode mode;
	RecentContent &recentContent;
	std::vector<Entry> entries;
	// display order: indices into entries, after sort + search filter
	std::vector<int> display;
	std::unordered_map<int, std::unique_ptr<Cell>> pool;
	Gfx::Text emptyText;
	Gfx::Text scanFolderText;
	Gfx::Text addFilesText;
	Gfx::Text searchText;
	Gfx::Text clearSearchText;
	Gfx::Text scanText;
	Gfx::IQuads selectQuad;
	Gfx::ITexQuads iconQuad;
	Gfx::ITexQuads plusQuad;
	Gfx::ITexQuads searchQuad;
	Gfx::ITexQuads starQuad;
	Gfx::ITexQuads starMarkQuad;

	// search + favorites filter (Library only)
	std::string searchQuery;
	std::u16string searchQuery16;
	bool favoritesOnly{};

	// collections (Library chip row; membership editing is Pro,
	// the row itself shows in both packages). collectionNames is
	// in chip order; selectedCollection empty = All.
	std::vector<std::string> collectionNames;
	std::string selectedCollection;
	std::vector<Chip> chips;
	std::string chipSig; // rebuild chip texts only on change
	int chipRowH{};
	int chipScrollX{};
	int chipContentW{};
	int chipScrollMax{};
	// chip-row pointer handling: tap selects, horizontal drag
	// scrolls the row, long-press renames/deletes a collection
	int chipPressed{-1};
	int chipDragStartX{};
	int chipDragStartScroll{};
	bool chipDragged{};
	bool chipLongPressFired{};
	int chipLongPressIdx{-1};
	Input::Event chipLongPressEvent;
	// collection targeted by the rename / new-collection text
	// entry flows (small delegate capture storage, as above)
	std::string pendingCollection;
	bool pendingNewForGame{};

	// folder scan (Library only): worker thread + completion event
	WorkThread scanThread;
	CustomEvent scanEvent;
	// prepareDraw() only runs on show/resume, not per frame, so
	// content that changes while this view stays on screen (scan /
	// add completion, search filter, scrolling into unbuilt rows)
	// asks for a prepare pass through this event from draw(),
	// mirroring FilePicker's thumbnail loading.
	mutable CustomEvent prepareEvent;
	// Long-press on a cell (both modes) opens the entry menu.
	// The entry is captured by path at press time,
	// so sort order and the Library search filter cannot make
	// the removal hit a different entry.
	// entry targeted by the rename / cover flows; kept in
	// members because the text-entry and file-picker delegates
	// only have small inline capture storage
	FS::FileString pendingMetaName;
	FS::PathString pendingMetaPath;
	Timer longPressTimer;
	Timer chipLongPressTimer;
	int longPressIdx{-1};
	FS::PathString longPressPath;
	FS::FileString longPressName;
	Input::Event longPressEvent;
	bool longPressFired{};
	std::atomic<size_t> scanFound{};
	std::vector<LibraryContentInfo> scanResult;
	bool scanning{};

	// effective settings (defaults in the free package)
	uint32_t settingsSig{};
	bool settingsLoaded{};
	int columns{};
	float thumbScale{1.f};
	float listThumbScale{1.f}; // list row thumbnail height factor
	int sortOrder{};
	bool listMode{};
	bool showNames{true};
	RecentContent::NameSize nameSize{RecentContent::NameSize::Normal};

	// layout, recomputed in place()
	int headerH{};
	int contentTop{}; // header + optional search bar
	int cellW{};
	int cellH{};
	int thumbW{};
	int thumbH{};
	int nameH{};
	int gap{};
	int contentH{};
	WRect iconRect{}; // customize (sliders)
	WRect plusRect{};
	WRect searchRect{};
	WRect starRect{};
	WRect searchBarRect{};
	WRect clearSearchRect{};
	WRect scanFolderRect{};
	WRect addFilesRect{};

	// selection: negative = header actions (see .cc),
	// 0..display-1 = cells
	int selected{-1};
	int pressed{-1};
	bool hasFocus{true};
	// set when the view is hidden/backgrounded: GL textures behind
	// pooled cells (name/initial glyphs, thumbnails) may be gone on
	// return even though the compiled flags still say otherwise,
	// so the pool is rebuilt on the next prepareDraw()
	bool poolStale{};

	bool isLibrary() const { return mode == Mode::Library; }
	bool isPro() const;
	void rebuildEntries();
	void rebuildDisplay();
	int autoColumns() const;
	int displayCount() const { return int(display.size()); }
	int rowCount() const;
	// display-index range covering visible rows +/- 2 buffer rows
	std::pair<int, int> visibleRange() const;
	WRect cellRect(int idx) const;
	WRect thumbRect(int idx) const;
	int cellAtPoint(WPt pos) const;
	Cell *cellFor(int idx, bool create);
	void compileNameText(Cell &cell, const Entry &entry);
	Gfx::GlyphTextureSet &nameFace();
	int nameFontH() const;
	void updateThumbDisplaySize(Cell &cell);
	void updatePool();
	void loadThumbnails();
	void scrollToSelected();
	void scrollToEntry(const FS::PathString &path);
	void activate(int idx, const Input::Event &e);
	void launchCell(int idx, const Input::Event &e);
	void startLongPress(int idx, const Input::Event &e);
	void cancelLongPress();
	void openEntryMenu();
	void confirmRemove(const FS::PathString &path,
		const FS::FileString &name, const Input::Event &e);
	void removeEntry(const FS::PathString &path);
	// entry menu actions (Pro-only except Favorite / Remove);
	// name is the original content name, the metadata key
	void toggleFavorite(const FS::FileString &name);
	// collections
	void rebuildChips();
	int chipAtPoint(WPt pos) const;
	WRect chipRect(int idx) const;
	void selectChip(int idx, const Input::Event &e);
	void openChipMenu();
	void openCollectionsDialog(const FS::FileString &name,
		const Input::Event &e);
	void setMembership(const FS::FileString &name,
		const std::string &collection, bool member);
	void promptNewCollection(const Input::Event &e, bool forGame);
	void createCollection(std::string name);
	void renameCollection(const std::string &oldName,
		const Input::Event &e);
	void applyCollectionRename(const std::string &oldName,
		std::string newName);
	void confirmDeleteCollection(const std::string &name,
		const Input::Event &e);
	void deleteCollection(const std::string &name);
	bool saveCollectionNames();
	void renameEntry(const FS::FileString &name, const Input::Event &e);
	void changeCover(const FS::FileString &name, const Input::Event &e);
	void removeCover(const FS::FileString &name);
	void applyCover(const FS::FileString &name, CStringView imagePath,
		const Input::Event &e);
	void saveMetaFor(const Entry &entry);
	void refreshAfterMetaChange(const FS::PathString &keepPath);
	void openCustomize(const Input::Event &e);
	void confirmClear(const Input::Event &e, View *customizeView = nullptr);
	// Library actions
	void openAddMenu(const Input::Event &e);
	void scanFolder(const Input::Event &e);
	void addFiles(const Input::Event &e);
	void startScan(std::string folderPath);
	void finishScan();
	void mergeIntoLibrary(std::vector<LibraryContentInfo> newEntries,
		bool fromScan);
	void openSearch(const Input::Event &e);
	void setSearchQuery(std::string query);
};

}
