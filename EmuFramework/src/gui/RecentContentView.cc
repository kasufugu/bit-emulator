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

#include "RecentContentView.hh"
#include <emuframework/TextHeadingMenuItem.hh>
#include <emuframework/AssetManager.hh>
#include <emuframework/BackupFolder.hh>
#include <emuframework/EmuApp.hh>
#include <emuframework/FilePicker.hh>
#include <emuframework/PromoDialogs.hh>
#include <emuframework/StateThumbnail.hh>
#include <emuframework/viewUtils.hh>
#include <unordered_set>
import imagine;

namespace EmuEx
{

namespace
{

constexpr SystemLogger log{"RecentContentView"};

// diag43: picker delegates capture `this`; if the view is destroyed
// while the system picker is in the foreground (window/surface
// recreation on resume), calling through the dangling pointer
// crashes the process. Delegates check this registry by pointer
// value before touching the view.
std::unordered_set<const void*> &liveRecentViews()
{
	static std::unordered_set<const void*> views;
	return views;
}
constexpr int selCustomize = -2;
constexpr int selPlus = -3;
constexpr int selSearch = -4;
constexpr int selClearSearch = -5;
constexpr int selScanFolder = -6;
constexpr int selAddFiles = -7;
constexpr int selFavorites = -8;
constexpr int selNone = -1;
// chip-row selection ids: selChipBase - chip index
constexpr int selChipBase = -100;
bool isChipSel(int sel) { return sel <= selChipBase; }
int chipSelIndex(int sel) { return selChipBase - sel; }

std::u16string lowerName(std::u16string_view s)
{
	std::u16string out{s};
	for(auto &c : out)
	{
		if(c >= u'A' && c <= u'Z')
			c += u'a' - u'A';
	}
	return out;
}

// Entry name for the remove confirmation, cut to a readable
// length on a UTF-8 codepoint boundary
std::string truncatedName(std::string_view name)
{
	constexpr size_t maxChars = 32;
	size_t chars = 0;
	size_t i = 0;
	while(i < name.size() && chars < maxChars)
	{
		auto c = (unsigned char)name[i];
		size_t len = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
		i = std::min(name.size(), i + len);
		chars++;
	}
	if(i >= name.size())
		return std::string{name};
	return std::format("{}…", name.substr(0, i));
}

std::string trimmed(std::string str)
{
	auto first = str.find_first_not_of(" \t\r\n");
	if(first == std::string::npos)
		return {};
	auto last = str.find_last_not_of(" \t\r\n");
	return str.substr(first, last - first + 1);
}

// Grid customize screen, titled after the screen it was opened from
// ("Recent Grid" / "Library Grid"). Free items (View, Clear,
// Sort Order, Show Collections, Name Size) sit at the top;
// the Pro-only items are grouped below a "Grid Customization"
// heading. In the free package the Pro items are labelled (Pro)
// and only show the Pro feature dialog.
class RecentGridCustomizeView : public TableView, public EmuAppHelper
{
public:
	RecentGridCustomizeView(ViewAttachParams attach, RecentContent &recent, bool library,
		std::function<void(const Input::Event &, View &)> onClear_):
		TableView{library ? "Library Grid" : "Recent Grid", attach, item},
		recent{recent},
		onClear{std::move(onClear_)},
		viewModeItems
		{
			{"Grid", attach, {.id = 0}},
			{"List", attach, {.id = 1}},
		},
		viewMode
		{
			"View", attach,
			MenuId{int(library ? recent.libraryViewMode : recent.viewMode)},
			viewModeItems,
			MultiChoiceMenuItem::Config
			{
				.defaultItemOnSelect = [this, library](TextMenuItem &item)
				{
					auto mode = RecentContent::ViewMode(uint8_t(item.id));
					if(library)
						this->recent.libraryViewMode = mode;
					else
						this->recent.viewMode = mode;
				},
			},
		},
		columnsItems
		{
			{"Auto", attach, {.id = 0}},
			{"2", attach, {.id = 2}},
			{"3", attach, {.id = 3}},
			{"4", attach, {.id = 4}},
			{"5", attach, {.id = 5}},
			{"6", attach, {.id = 6}},
		},
		columns
		{
			label("Columns"), attach,
			MenuId{isProAppPackage() ?
				(library ? recent.libraryGridColumns : recent.gridColumns) : 0},
			columnsItems,
			MultiChoiceMenuItem::Config
			{
				.onSelect = [this](MultiChoiceMenuItem &item, View &view, const Input::Event &e)
				{
					if(!gatePro())
						return;
					item.defaultOnSelect(view, e);
				},
				.defaultItemOnSelect = [this, library](TextMenuItem &item)
				{
					if(library)
						this->recent.libraryGridColumns = uint8_t(item.id);
					else
						this->recent.gridColumns = uint8_t(item.id);
				},
			},
		},
		thumbSizeItems
		{
			{"Small", attach, {.id = 0}},
			{"Medium", attach, {.id = 1}},
			{"Large", attach, {.id = 2}},
		},
		thumbSize
		{
			label("Thumbnail Size"), attach,
			MenuId{isProAppPackage() ?
				int(library ? recent.libraryGridThumbnailSize
					: recent.gridThumbnailSize) : 1},
			thumbSizeItems,
			MultiChoiceMenuItem::Config
			{
				.onSelect = [this](MultiChoiceMenuItem &item, View &view, const Input::Event &e)
				{
					if(!gatePro())
						return;
					item.defaultOnSelect(view, e);
				},
				.defaultItemOnSelect = [this, library](TextMenuItem &item)
				{
					auto size = RecentContent::GridThumbnailSize(uint8_t(item.id));
					if(library)
						this->recent.libraryGridThumbnailSize = size;
					else
						this->recent.gridThumbnailSize = size;
				},
			},
		},
		showNames
		{
			label("Show Names"), attach,
			!isProAppPackage() ||
				(library ? recent.libraryGridShowNames : recent.gridShowNames),
			[this, library](BoolMenuItem &item)
			{
				if(!gatePro())
					return;
				bool show = item.flipBoolValue(*this);
				if(library)
					this->recent.libraryGridShowNames = show;
				else
					this->recent.gridShowNames = show;
			},
		},
		sortItems
		{
			{sortLabel(0, library), attach, {.id = 0}},
			{sortLabel(1, library), attach, {.id = 1}},
			{sortLabel(2, library), attach, {.id = 2}},
			{sortLabel(3, library), attach, {.id = 3}},
		},
		sortOrder
		{
			"Sort Order", attach,
			MenuId{int(library ? recent.libraryGridSortOrder
				: recent.gridSortOrder)},
			sortItems,
			MultiChoiceMenuItem::Config
			{
				.onSelect = [](MultiChoiceMenuItem &item, View &view, const Input::Event &e)
				{
					item.defaultOnSelect(view, e);
				},
				.defaultItemOnSelect = [this, library](TextMenuItem &item)
				{
					// all sort orders are free
					auto order = RecentContent::GridSortOrder(uint8_t(item.id));
					if(library)
						this->recent.libraryGridSortOrder = order;
					else
						this->recent.gridSortOrder = order;
				},
			},
		},
		showCollections
		{
			"Show Collections", attach,
			recent.libraryShowCollections,
			[this](BoolMenuItem &item)
			{
				this->recent.libraryShowCollections =
					item.flipBoolValue(*this);
			},
		},
		nameSizeItems
		{
			{"Small", attach, {.id = 0}},
			{"Normal", attach, {.id = 1}},
			{"Large", attach, {.id = 2}},
		},
		nameSize
		{
			"Name Size", attach,
			MenuId{int(library ? recent.libraryGridNameSize
				: recent.gridNameSize)},
			nameSizeItems,
			MultiChoiceMenuItem::Config
			{
				.defaultItemOnSelect = [this, library](TextMenuItem &item)
				{
					// name size is free (readability)
					auto size = RecentContent::NameSize(uint8_t(item.id));
					if(library)
						this->recent.libraryGridNameSize = size;
					else
						this->recent.gridNameSize = size;
				},
			},
		},
		clearItem
		{
			library ? "Clear Library" : "Clear List", attach,
			[this](const Input::Event &e) { onClear(e, *this); }
		},
		proHeading
		{
			isProAppPackage() ? "Grid Customization" :
				"Grid Customization (Pro)", attach
		}
	{
		item.emplace_back(&viewMode);
		item.emplace_back(&clearItem);
		item.emplace_back(&sortOrder);
		if(library)
			item.emplace_back(&showCollections);
		item.emplace_back(&nameSize);
		item.emplace_back(&proHeading);
		item.emplace_back(&columns);
		item.emplace_back(&thumbSize);
		item.emplace_back(&showNames);
	}

private:
	RecentContent &recent;
	std::function<void(const Input::Event &, View &)> onClear;
	std::vector<MenuItem*> item;
	TextMenuItem viewModeItems[2];
	MultiChoiceMenuItem viewMode;
	TextMenuItem columnsItems[6];
	MultiChoiceMenuItem columns;
	TextMenuItem thumbSizeItems[3];
	MultiChoiceMenuItem thumbSize;
	BoolMenuItem showNames;
	TextMenuItem sortItems[4];
	MultiChoiceMenuItem sortOrder;
	BoolMenuItem showCollections;
	TextMenuItem nameSizeItems[3];
	MultiChoiceMenuItem nameSize;
	TextMenuItem clearItem;
	TextHeadingMenuItem proHeading;

	static std::string label(const char *name)
	{
		return isProAppPackage() ? name : std::format("{} (Pro)", name);
	}

	static std::string sortLabel(int id, bool)
	{
		return id == 0 ? "Recently Played" :
			id == 1 ? "Name (A-Z)" :
			id == 2 ? "Name (Z-A)" : "Favorites First";
	}

	bool gatePro()
	{
		if(isProAppPackage())
			return true;
		showProFeatureDialog(app(), attachParams(), "Grid customization");
		return false;
	}
};

} // namespace

RecentContentView::Cell::Cell(ViewAttachParams attach, const Entry &entry):
	nameText{attach.rendererTask, entry.name16, &attach.viewManager.defaultFace},
	initialText{attach.rendererTask,
		entry.name16.empty() ? std::u16string{u"?"} :
			std::u16string{entry.name16.substr(0, 1)},
		&attach.viewManager.defaultBoldFace},
	thumbQuad{attach.rendererTask, {.size = 1}},
	coverFill{entry.hasCover && entry.coverFill} {}

RecentContentView::RecentContentView(ViewAttachParams attach,
	RecentContent &recentContent_, Mode mode_):
	ScrollView{attach},
	mode{mode_},
	recentContent{recentContent_},
	emptyText{attach.rendererTask,
		mode_ == Mode::Library ? u"No games in library" : u"No recent content",
		&attach.viewManager.defaultFace},
	scanFolderText{attach.rendererTask, u"Scan Folder",
		&attach.viewManager.defaultFace},
	addFilesText{attach.rendererTask, u"Add Files",
		&attach.viewManager.defaultFace},
	searchText{attach.rendererTask, u"", &attach.viewManager.defaultFace},
	clearSearchText{attach.rendererTask, u"×", &attach.viewManager.defaultFace},
	scanText{attach.rendererTask, u"", &attach.viewManager.defaultFace},
	selectQuad{attach.rendererTask, {.size = 1}},
	iconQuad{attach.rendererTask, {.size = 1}},
	plusQuad{attach.rendererTask, {.size = 1}},
	searchQuad{attach.rendererTask, {.size = 1}},
	starQuad{attach.rendererTask, {.size = 1}},
	starMarkQuad{attach.rendererTask, {.size = 1}},
	scanEvent{{.debugLabel = "Library::scanEvent",
		.eventLoop = EventLoop::forThread()}, {}},
	prepareEvent{{.debugLabel = "RecentContent::prepareEvent",
		.eventLoop = EventLoop::forThread()}, {}},
	longPressTimer{{.debugLabel = "RecentContent::longPressTimer",
		.eventLoop = EventLoop::forThread()},
		[this]() { openEntryMenu(); }},
	chipLongPressTimer{{.debugLabel = "RecentContent::chipLongPressTimer",
		.eventLoop = EventLoop::forThread()},
		[this]() { openChipMenu(); }}
{
	liveRecentViews().insert(this); // diag43
	selectQuad.write(0, {.bounds = {{}, {1, 1}}});
	scanEvent.setCallback([this]()
	{
		if(scanThread.isWorking())
		{
			scanText.resetString(std::format("Scanning… {} found",
				scanFound.load(std::memory_order_relaxed)));
			scanText.compile();
			scanText.makeGlyphs();
			postDraw();
		}
		else if(scanning)
		{
			finishScan();
		}
	});
	prepareEvent.setCallback([this]()
	{
		prepareDraw();
		postDraw();
	});
	rebuildEntries();
	refreshSettings();
}

RecentContentView::~RecentContentView()
{
	liveRecentViews().erase(this); // diag43
	longPressTimer.cancel();
	chipLongPressTimer.cancel();
	prepareEvent.cancel();
	scanEvent.cancel();
	scanThread.stop();
}

bool RecentContentView::isPro() const
{
	return isProAppPackage();
}

void RecentContentView::rebuildEntries()
{
	if(isLibrary())
	{
		// The Library list is not restored from Backup (see
		// StateThumbnail.hh); drop any legacy library.meta
		// mirror once so it cannot resurrect a stale list.
		static bool mirrorChecked{};
		if(!mirrorChecked)
		{
			mirrorChecked = true;
			removeLibraryListMirror(appContext(),
				system().shortSystemName());
		}
	}
	// Favorites and collections are free (collections capped
	// at 3 creations in the free package; restored extras stay
	// usable); custom names / covers are Pro metadata. All are
	// keyed by content name and shared by Library and Recent.
	// The free package does not apply name/cover metadata (a
	// restored backup must not turn those Pro features on).
	bool pro = isPro();
	auto meta = loadAllContentMeta(appContext(),
		system().shortSystemName());
	// Collection chip order: definitions (creation order) first,
	// then any name only referenced by a membership (e.g. a
	// single-game Auto Backup restored without the definitions).
	collectionNames = loadCollectionDefinitions(appContext(),
		system().shortSystemName());
	for(auto &[game, m] : meta)
		for(auto &col : m.collections)
			if(std::find(collectionNames.begin(),
				collectionNames.end(), col) ==
				collectionNames.end())
				collectionNames.push_back(col);
	if(selectedCollection.size() &&
		std::find(collectionNames.begin(), collectionNames.end(),
			selectedCollection) == collectionNames.end())
		selectedCollection.clear();
	auto makeEntry = [&meta, pro](const FS::PathString &path,
		const FS::FileString &name)
	{
		Entry entry;
		entry.path = path;
		entry.name = name;
		if(auto it = meta.find(std::string{name}); it != meta.end())
		{
			entry.favorite = it->second.favorite;
			entry.collections = it->second.collections;
			if(pro)
			{
				entry.displayName = it->second.displayName;
				entry.hasCover = it->second.hasCover;
				entry.coverFill = it->second.coverFill;
			}
		}
		auto shown = entry.displayName.size() ?
			std::string_view{entry.displayName} : std::string_view{name};
		entry.name16 = toUTF16String(shown);
		entry.lowerName16 = lowerName(entry.name16);
		entry.lowerOrigName16 = lowerName(toUTF16String(name));
		return entry;
	};
	entries.clear();
	if(isLibrary())
	{
		entries.reserve(app().libraryContent.size());
		for(auto &e : app().libraryContent)
			entries.push_back(makeEntry(e.path, e.name));
	}
	else
	{
		entries.reserve(recentContent.size());
		for(auto &e : recentContent)
			entries.push_back(makeEntry(e.path, e.name));
	}
	rebuildDisplay();
}

void RecentContentView::rebuildDisplay()
{
	// hiding the chip row also drops any collection filter
	if(isLibrary() && !recentContent.libraryShowCollections)
		selectedCollection.clear();
	display.clear();
	display.reserve(entries.size());
	auto query = lowerName(searchQuery16);
	for(int i = 0; i < int(entries.size()); i++)
	{
		if(favoritesOnly && !entries[i].favorite)
			continue;
		// collection filter (Library chip row); search below
		// then applies inside the selected collection
		if(isLibrary() && selectedCollection.size() &&
			std::find(entries[i].collections.begin(),
				entries[i].collections.end(),
				selectedCollection) ==
				entries[i].collections.end())
			continue;
		// search matches the custom display name and the
		// original content name
		if(query.empty() ||
			entries[i].lowerName16.find(query) != std::u16string::npos ||
			entries[i].lowerOrigName16.find(query) != std::u16string::npos)
			display.push_back(i);
	}
	// Sort order is per-screen: Recent defaults to history order,
	// Library to name order (see refreshSettings).
	int effectiveSort = sortOrder;
	if(effectiveSort == 1 || effectiveSort == 2)
	{
		bool desc = effectiveSort == 2;
		std::stable_sort(display.begin(), display.end(),
			[this, desc](int a, int b)
			{
				return desc ? entries[a].lowerName16 > entries[b].lowerName16
					: entries[a].lowerName16 < entries[b].lowerName16;
			});
	}
	else if(effectiveSort == 3)
	{
		// Favorites First: stable, so the base order (Library
		// name order / Recent history order) survives inside
		// each group
		std::stable_partition(display.begin(), display.end(),
			[this](int i) { return entries[i].favorite; });
	}
	pool.clear();
	if(selected >= displayCount()) // diag43: == is out of range too
		selected = selNone;
}

void RecentContentView::refreshSettings()
{
	bool pro = isPro();
	// Customize settings are stored per-screen (Recent / Library);
	// Library sort defaults to name order
	bool library = isLibrary();
	auto viewModeVal = library ? recentContent.libraryViewMode :
		recentContent.viewMode;
	auto columnsVal = library ? recentContent.libraryGridColumns :
		recentContent.gridColumns;
	auto thumbSizeVal = library ? recentContent.libraryGridThumbnailSize :
		recentContent.gridThumbnailSize;
	bool showNamesVal = library ? recentContent.libraryGridShowNames :
		recentContent.gridShowNames;
	// all sort orders are free in both packages
	int newSort = int(library ? recentContent.libraryGridSortOrder
		: recentContent.gridSortOrder);
	// name size is free in both packages
	auto nameSizeVal = library ? recentContent.libraryGridNameSize :
		recentContent.gridNameSize;
	// view mode, sort and name size apply in both packages;
	// the rest is Pro-only
	uint32_t sig = uint32_t(viewModeVal) << 28 |
		uint32_t(newSort) << 24 |
		uint32_t(recentContent.libraryShowCollections) << 20 |
		uint32_t(nameSizeVal) << 18;
	if(pro)
	{
		sig |= uint32_t(columnsVal) |
			uint32_t(thumbSizeVal) << 8 |
			uint32_t(showNamesVal) << 16;
	}
	size_t sourceSize = isLibrary() ? app().libraryContent.size() :
		recentContent.size();
	if(settingsLoaded && sig == settingsSig && entries.size() == sourceSize)
		return;
	settingsLoaded = true;
	settingsSig = sig;
	listMode = viewModeVal == RecentContent::ViewMode::List;
	thumbScale = .84f;
	listThumbScale = 1.f;
	showNames = true;
	if(pro)
	{
		showNames = showNamesVal;
		switch(thumbSizeVal)
		{
			case RecentContent::GridThumbnailSize::Small:
				thumbScale = .60f;
				listThumbScale = .72f;
				break;
			case RecentContent::GridThumbnailSize::Medium:
				thumbScale = .84f;
				listThumbScale = 1.f;
				break;
			case RecentContent::GridThumbnailSize::Large:
				thumbScale = 1.f;
				listThumbScale = 1.45f;
				break;
		}
	}
	sortOrder = newSort;
	if(nameSize != nameSizeVal)
	{
		// pooled name texts were compiled with the old face
		nameSize = nameSizeVal;
		pool.clear();
	}
	if(entries.size() != sourceSize)
		rebuildEntries();
	else
		rebuildDisplay();
	place();
	postDraw();
}

int RecentContentView::autoColumns() const
{
	double targetMM = 30.;
	if(isPro())
	{
		switch(isLibrary() ? recentContent.libraryGridThumbnailSize :
			recentContent.gridThumbnailSize)
		{
			case RecentContent::GridThumbnailSize::Small: targetMM = 20.; break;
			case RecentContent::GridThumbnailSize::Medium: targetMM = 30.; break;
			case RecentContent::GridThumbnailSize::Large: targetMM = 44.; break;
		}
	}
	int targetW = std::max(1, window().widthMMInPixels(targetMM));
	int cols = std::max(1, viewRect().xSize() / targetW);
	int fontH = manager().defaultFace.nominalHeight();
	while(cols > 2 && viewRect().xSize() / cols < fontH * 5)
		cols--;
	return std::clamp(cols, 2, 6);
}

int RecentContentView::rowCount() const
{
	if(!columns || display.empty())
		return 0;
	return (displayCount() + columns - 1) / columns;
}

std::pair<int, int> RecentContentView::visibleRange() const
{
	if(!columns || !cellH || display.empty())
		return {};
	int rowH = cellH + gap;
	int firstRow = std::max(0, (scrollOffset() - contentTop) / rowH - 2);
	int lastRow = (scrollOffset() + viewRect().ySize()) / rowH + 2;
	int first = std::min(displayCount(), firstRow * columns);
	int last = std::min(displayCount(), (lastRow + 1) * columns);
	return {first, std::max(first, last)};
}

Gfx::GlyphTextureSet &RecentContentView::nameFace()
{
	switch(nameSize)
	{
		case RecentContent::NameSize::Small: return app().nameSmallFace;
		case RecentContent::NameSize::Large: return app().nameLargeFace;
		default: return manager().defaultFace;
	}
}

int RecentContentView::nameFontH() const
{
	// nominalHeight of the name face; the small/large faces are
	// 0.8x / 1.25x the default (see EmuApp)
	int fontH = manager().defaultFace.nominalHeight();
	switch(nameSize)
	{
		case RecentContent::NameSize::Small: return fontH * 4 / 5;
		case RecentContent::NameSize::Large: return fontH * 5 / 4;
		default: return fontH;
	}
}

void RecentContentView::compileNameText(Cell &cell, const Entry &entry)
{
	int maxW = std::max(1, listMode ?
		cellW - thumbW - gap * 2 : cellW - gap);
	cell.nameText.setFace(&nameFace());
	std::u16string str = entry.name16;
	for(;;)
	{
		cell.nameText.resetString(str);
		cell.nameText.compile({.maxLineSize = maxW, .maxLines = 2,
			.alignment = listMode ? Gfx::TextAlignment::left :
				Gfx::TextAlignment::center});
		if(cell.nameText.width() <= maxW || str.size() <= 1)
			break;
		bool hasEllipsis = str.ends_with(u"…");
		if(hasEllipsis)
			str.pop_back();
		if(!str.empty())
			str.pop_back();
		str += u"…";
	}
	cell.nameCompiled = true;
	if(!cell.initialCompiled)
	{
		cell.initialText.compile();
		cell.initialCompiled = true;
	}
}

void RecentContentView::place()
{
	auto rect = viewRect();
	if(rect.xSize() <= 0 || rect.ySize() <= 0)
		return;
	int fontH = manager().defaultFace.nominalHeight();
	gap = std::max(4, fontH / 3);
	headerH = fontH * 2;
	// collection chip row: Library only, free + Pro (free is
	// capped at 3 collections). Hidden when the Show
	// Collections toggle is off or the library is empty.
	chipRowH = isLibrary() && recentContent.libraryShowCollections &&
		!entries.empty() ? fontH * 8 / 5 : 0;
	bool searchActive = isLibrary() && !searchQuery.empty();
	contentTop = headerH + chipRowH + (searchActive ? fontH * 2 : 0);
	if(isLibrary())
		rebuildChips();
	if(listMode)
	{
		columns = 1;
		cellW = rect.xSize() - gap * 2;
		thumbH = std::max(fontH * 2, int(fontH * 3 * listThumbScale));
		thumbW = thumbH * 4 / 3;
		nameH = 0;
		// two name lines must fit even with Large names and
		// Small thumbnails
		cellH = std::max(thumbH, nameFontH() * 2) + gap;
	}
	else
	{
		auto columnsVal = isLibrary() ? recentContent.libraryGridColumns :
			recentContent.gridColumns;
		columns = (isPro() && columnsVal >= 2) ?
			columnsVal : autoColumns();
		cellW = (rect.xSize() - gap * (columns + 1)) / columns;
		thumbW = std::max(1, int(cellW * thumbScale));
		thumbH = thumbW * 3 / 4;
		nameH = showNames ? nameFontH() * 2 + gap / 2 : 0;
		cellH = thumbH + nameH;
	}
	int rows = rowCount();
	int gridH = rows ? rows * cellH + (rows + 1) * gap : gap;
	contentH = contentTop + gridH + gap;
	setContentSize({rect.xSize(), contentH});

	// header icons, right-aligned:
	// [favorites] [search] [plus] [customize] (Library)
	int iconSize = headerH - gap;
	auto placeIcon = [&](WRect &iconRectOut, Gfx::ITexQuads &quad,
		AssetID asset, int slotFromRight)
	{
		iconRectOut = makeWindowRectRel(
			{rect.x2 - gap - iconSize - slotFromRight * (iconSize + gap),
			 rect.y + gap / 2},
			{iconSize, iconSize});
		if(auto tex = app().asset(asset))
		{
			int pad = iconSize / 6;
			quad.write(0, {.bounds = makeWindowRectRel(
				{pad, pad}, {iconSize - pad * 2, iconSize - pad * 2}).as<int16_t>(),
				.textureSpan = tex});
		}
	};
	placeIcon(iconRect, iconQuad, AssetID::customize, 0);
	if(isLibrary())
	{
		placeIcon(plusRect, plusQuad, AssetID::plus, 1);
		placeIcon(searchRect, searchQuad, AssetID::search, 2);
		placeIcon(starRect, starQuad, AssetID::star, 3);
	}
	// favorite mark drawn over a cell's thumbnail corner
	{
		int markSize = std::max(12, fontH);
		if(auto tex = app().asset(AssetID::star))
			starMarkQuad.write(0, {.bounds =
				WRect{{0, 0}, {markSize, markSize}}.as<int16_t>(),
				.textureSpan = tex});
	}

	if(searchActive)
	{
		searchBarRect = makeWindowRectRel(
			{rect.x + gap, rect.y + headerH + chipRowH},
			{rect.xSize() - gap * 2, fontH * 2});
		clearSearchRect = makeWindowRectRel(
			{searchBarRect.x2 - fontH * 2, searchBarRect.y},
			{fontH * 2, fontH * 2});
		searchText.resetString(std::format("\"{}\" - {} {}",
			searchQuery, displayCount(),
			displayCount() == 1 ? "game" : "games"));
		searchText.compile();
		clearSearchText.compile();
	}

	// Library empty state: two large buttons under the message
	if(isLibrary() && entries.empty())
	{
		int btnW = std::min(rect.xSize() - gap * 4, fontH * 14);
		int btnH = fontH * 2 + gap;
		int btnX = rect.xCenter() - btnW / 2;
		int btnY = rect.y + contentTop + fontH * 3;
		scanFolderRect = makeWindowRectRel({btnX, btnY}, {btnW, btnH});
		addFilesRect = makeWindowRectRel(
			{btnX, btnY + btnH + gap}, {btnW, btnH});
		scanFolderText.compile();
		addFilesText.compile();
	}

	emptyText.resetString(
		isLibrary() && selectedCollection.size() && !entries.empty() ?
			u"No games in this collection" :
		isLibrary() && favoritesOnly && !entries.empty() ?
			u"No favorites" :
		isLibrary() ? u"No games in library" : u"No recent content");
	emptyText.compile();
	// layout changed: pooled cells keep their thumbnails but names
	// must be recompiled for the new cell width (lazily, budgeted)
	for(auto &[idx, cell] : pool)
	{
		cell->nameCompiled = false;
		updateThumbDisplaySize(*cell);
	}
	scrollToSelected();
}

WRect RecentContentView::cellRect(int idx) const
{
	auto rect = viewRect();
	int col = idx % columns;
	int row = idx / columns;
	return makeWindowRectRel(
		{rect.x + gap + col * (cellW + gap),
		 rect.y + contentTop + gap + row * (cellH + gap) - scrollOffset()},
		{cellW, cellH});
}

WRect RecentContentView::thumbRect(int idx) const
{
	auto cr = cellRect(idx);
	if(listMode)
		return makeWindowRectRel(
			{cr.x, cr.y + (cellH - thumbH) / 2}, {thumbW, thumbH});
	return makeWindowRectRel(
		{cr.x + (cellW - thumbW) / 2, cr.y}, {thumbW, thumbH});
}

void RecentContentView::updateThumbDisplaySize(Cell &cell)
{
	if(cell.thumbState != 1 || !cell.thumb)
		return;
	auto texSize = cell.thumb.size(0);
	if(cell.coverFill && texSize.x > 0 && texSize.y > 0)
	{
		// Fill: cover the whole 4:3 frame, cropping the image
		// center to 4:3 through the texture coordinates
		cell.thumbDisplaySize = {thumbW, thumbH};
		float imgAspect = float(texSize.x) / float(texSize.y);
		float frameAspect = float(thumbW) / float(thumbH);
		FRect span{{}, {1.f, 1.f}};
		if(imgAspect > frameAspect)
		{
			float keep = frameAspect / imgAspect;
			span.x = (1.f - keep) / 2.f;
			span.x2 = span.x + keep;
		}
		else
		{
			float keep = imgAspect / frameAspect;
			span.y = (1.f - keep) / 2.f;
			span.y2 = span.y + keep;
		}
		cell.thumbQuad.write(0, {.bounds =
			WRect{{0, 0}, cell.thumbDisplaySize}.as<int16_t>(),
			.textureSpan = {&cell.thumb, span}});
		return;
	}
	// Fit (and screenshot thumbnails): whole image inside the
	// frame, aspect preserved, margins show the frame color
	int availW = thumbW;
	int availH = thumbH;
	int dispW = availW;
	int dispH = texSize.x > 0 ? texSize.y * dispW / texSize.x : availH;
	if(dispH > availH)
	{
		dispH = availH;
		dispW = texSize.y > 0 ? texSize.x * dispH / texSize.y : availW;
	}
	cell.thumbDisplaySize = {std::max(1, dispW), std::max(1, dispH)};
	cell.thumbQuad.write(0, {.bounds =
		WRect{{0, 0}, cell.thumbDisplaySize}.as<int16_t>()});
}

int RecentContentView::cellAtPoint(WPt pos) const
{
	if(iconRect.overlaps(pos))
		return selCustomize;
	if(isLibrary())
	{
		if(plusRect.overlaps(pos))
			return selPlus;
		if(searchRect.overlaps(pos))
			return selSearch;
		if(starRect.overlaps(pos))
			return selFavorites;
		if(!searchQuery.empty() && clearSearchRect.overlaps(pos))
			return selClearSearch;
		if(entries.empty())
		{
			if(scanFolderRect.overlaps(pos))
				return selScanFolder;
			if(addFilesRect.overlaps(pos))
				return selAddFiles;
			return selNone;
		}
	}
	if(isLibrary())
	{
		if(int chip = chipAtPoint(pos); chip >= 0)
			return selChipBase - chip;
	}
	if(!columns || !cellH || display.empty())
		return selNone;
	auto rect = viewRect();
	int x = pos.x - rect.x - gap;
	int y = pos.y - rect.y - contentTop - gap + scrollOffset();
	if(x < 0 || y < 0)
		return selNone;
	int col = x / (cellW + gap);
	int row = y / (cellH + gap);
	if(col >= columns || x % (cellW + gap) > cellW ||
		y % (cellH + gap) > cellH)
		return selNone;
	int idx = row * columns + col;
	return idx < displayCount() ? idx : selNone;
}

RecentContentView::Cell *RecentContentView::cellFor(int idx, bool create)
{
	auto it = pool.find(idx);
	if(it != pool.end())
		return it->second.get();
	if(!create)
		return nullptr;
	auto cell = std::make_unique<Cell>(attachParams(), entries[display[idx]]);
	auto *ptr = cell.get();
	pool.emplace(idx, std::move(cell));
	return ptr;
}

void RecentContentView::updatePool()
{
	auto [first, last] = visibleRange();
	// evict cells that scrolled out of the window, freeing their
	// text and thumbnail textures
	for(auto it = pool.begin(); it != pool.end();)
	{
		if(it->first < first || it->first >= last)
			it = pool.erase(it);
		else
			++it;
	}
	// create/compile visible cells first, then buffer rows, with a
	// per-frame budget so opening a 1000-entry library never stalls
	int nameBudget = 12;
	bool pending = false;
	auto rect = viewRect();
	for(int i = first; i < last; i++)
	{
		auto cr = cellRect(i);
		bool visible = cr.y2 >= rect.y + contentTop && cr.y <= rect.y2;
		auto *cell = cellFor(i, true);
		if(!cell->nameCompiled)
		{
			if(visible || nameBudget > 0)
			{
				compileNameText(*cell, entries[display[i]]);
				nameBudget--;
			}
			else
				pending = true;
		}
	}
	if(pending)
		postDraw();
}

void RecentContentView::loadThumbnails()
{
	// placeholder flow: while scrolling fast, don't chase thumbnails
	// that are already off screen; load once movement settles
	if(std::abs(scrollVel) > 1200.f)
	{
		postDraw();
		return;
	}
	auto [first, last] = visibleRange();
	int budget = 4;
	bool pending = false;
	for(int i = first; i < last; i++)
	{
		auto *cell = cellFor(i, false);
		if(!cell || cell->thumbState)
			continue;
		if(budget <= 0)
		{
			pending = true;
			break;
		}
		budget--;
		auto &entry = entries[display[i]];
		// a custom cover wins over the screenshot thumbnail and
		// is never overwritten by gameplay
		if(entry.hasCover)
			cell->thumb = loadContentCover(renderer(), appContext(),
				system().shortSystemName(), entry.name);
		if(!cell->thumb)
		{
			cell->coverFill = false;
			cell->thumb = loadContentThumbnail(renderer(), appContext(),
				system().shortSystemName(), entry.name, entry.path);
		}
		if(cell->thumb)
		{
			cell->thumbState = 1;
			updateThumbDisplaySize(*cell);
		}
		else
		{
			cell->thumbState = 2;
		}
	}
	if(pending || budget < 4)
		postDraw();
}

void RecentContentView::prepareDraw()
{
	refreshSettings();
	if(poolStale)
	{
		// Returning from the background (or from a view that was
		// on top while backgrounded) can leave pooled cells with
		// dead glyph/thumbnail textures while their compiled flags
		// still claim they are ready, which showed as names
		// disappearing. Drop the pool and rebuild the visible
		// window; place() also recompiles the fixed texts and
		// header icon quads. Shared by Recent and Library modes.
		poolStale = false;
		pool.clear();
		place();
	}
	updatePool();
	loadThumbnails();
	for(auto &[idx, cell] : pool)
	{
		if(cell->nameCompiled)
			cell->nameText.makeGlyphs();
		if(cell->initialCompiled)
			cell->initialText.makeGlyphs();
	}
	for(auto &chip : chips)
		if(chip.text)
			chip.text->makeGlyphs();
	emptyText.makeGlyphs();
	scanFolderText.makeGlyphs();
	addFilesText.makeGlyphs();
	searchText.makeGlyphs();
	clearSearchText.makeGlyphs();
	scanText.makeGlyphs();
}

void RecentContentView::draw(Gfx::RendererCommands &__restrict__ cmds, ViewDrawParams) const
{
	using namespace IG::Gfx;
	auto rect = viewRect();
	auto &basicEffect = cmds.basicEffect();
	auto gridRect = rect;
	gridRect.y += contentTop;
	cmds.setClipRect(renderer().makeClipRect(window(), gridRect));
	cmds.setClipTest(true);

	auto drawRect = [&](WRect r, Color color)
	{
		cmds.set(BlendMode::ALPHA);
		cmds.setColor(color);
		basicEffect.disableTexture(cmds);
		basicEffect.setModelView(cmds, Mat4::makeTranslateScale(r));
		cmds.drawQuad(selectQuad, 0);
		basicEffect.setModelView(cmds, Mat4::ident());
	};
	auto frameColor = Color{.16f, .16f, .16f, 1.f};
	auto [first, last] = visibleRange();
	// Cells are built in prepareDraw(), which does not run per
	// frame: if the visible window contains unbuilt cells (scan /
	// add just finished, search filter changed, scrolled into new
	// rows), request a prepare pass so names, initials and
	// thumbnails appear without leaving and re-entering the view.
	// Thumbnail-only work is skipped while scrolling fast so the
	// placeholder flow keeps flowing.
	for(int i = first; i < last; i++)
	{
		auto it = pool.find(i);
		if(it == pool.end() || !it->second->nameCompiled ||
			(!it->second->thumbState && std::abs(scrollVel) <= 1200.f))
		{
			prepareEvent.notify();
			break;
		}
	}

	// thumbnail frames for the visible window only
	cmds.set(BlendMode::OFF);
	for(int i = first; i < last; i++)
		drawRect(thumbRect(i), frameColor);

	// selection highlight
	auto drawSelection = [&](WRect r)
	{
		drawRect(r, hasFocus ? Color{.2f, .71f, .9f, 1.f / 3.f}
			: Color{.2f / 3.f, .71f / 3.f, .9f / 3.f, 1.f / 3.f});
	};
	if(selected >= 0 && selected < displayCount())
		drawSelection(cellRect(selected));

	// cells in the visible window
	for(int i = first; i < last; i++)
	{
		auto cr = cellRect(i);
		if(cr.y2 < rect.y + contentTop || cr.y > rect.y2)
			continue;
		auto it = pool.find(i);
		if(it == pool.end())
			continue;
		auto &cell = *it->second;
		auto tr = thumbRect(i);
		if(cell.thumbState == 1 && cell.thumb)
		{
			cmds.set(BlendMode::OFF);
			cmds.setColor(ColorName::WHITE);
			auto pos = tr.pos(C2DO) - WPt{cell.thumbDisplaySize.x / 2,
				cell.thumbDisplaySize.y / 2};
			basicEffect.setModelView(cmds, Mat4::makeTranslate(pos));
			cmds.setVertexArray(cell.thumbQuad);
			basicEffect.drawSprite(cmds, 0, cell.thumb);
			basicEffect.setModelView(cmds, Mat4::ident());
		}
		else if(cell.initialCompiled)
		{
			// placeholder: initial letter, plus the name when names
			// are hidden so the cell stays identifiable
			basicEffect.enableAlphaTexture(cmds);
			cell.initialText.draw(cmds, tr.pos(C2DO), C2DO,
				Color{.55f, .55f, .55f});
			if(!showNames && !listMode && cell.nameCompiled)
			{
				auto namePos = WPt{cr.xCenter(), tr.y2 - gap / 2};
				cell.nameText.draw(cmds, namePos, CB2DO, ColorName::WHITE);
			}
		}
		if(!cell.nameCompiled)
			continue;
		if(listMode)
		{
			basicEffect.enableAlphaTexture(cmds);
			auto namePos = WPt{tr.x2 + gap, cr.yCenter()};
			cell.nameText.draw(cmds, namePos, LC2DO, ColorName::WHITE);
		}
		else if(showNames)
		{
			basicEffect.enableAlphaTexture(cmds);
			auto namePos = WPt{cr.xCenter(), tr.y2 + gap / 2};
			cell.nameText.draw(cmds, namePos, CT2DO, ColorName::WHITE);
		}
		if(entries[display[i]].favorite)
		{
			cmds.set(BlendMode::PREMULT_ALPHA);
			cmds.setColor(Color{1.f, .78f, .18f, 1.f});
			basicEffect.setModelView(cmds, Mat4::makeTranslate(
				WPt{tr.x + gap / 2, tr.y + gap / 2}));
			cmds.setVertexArray(starMarkQuad);
			basicEffect.drawSprite(cmds, 0, app().asset(AssetID::star));
			basicEffect.setModelView(cmds, Mat4::ident());
		}
	}

	if(display.empty())
	{
		basicEffect.enableAlphaTexture(cmds);
		emptyText.draw(cmds,
			WPt{rect.xCenter(), rect.y + contentTop + gap}, CT2DO,
			Color{.55f, .55f, .55f});
	}

	// Library empty state buttons
	if(isLibrary() && entries.empty() && !scanning)
	{
		for(auto [btnRect, text, sel] : {
			std::tuple{scanFolderRect, &scanFolderText, selScanFolder},
			std::tuple{addFilesRect, &addFilesText, selAddFiles}})
		{
			drawRect(btnRect, frameColor);
			if(selected == sel)
				drawSelection(btnRect);
			basicEffect.enableAlphaTexture(cmds);
			text->draw(cmds, WPt{btnRect.xCenter(), btnRect.yCenter()},
				C2DO, ColorName::WHITE);
		}
	}

	// header (fixed, does not scroll)
	cmds.setClipRect(renderer().makeClipRect(window(), rect));
	auto drawIcon = [&](WRect iconRectOut, const Gfx::ITexQuads &quad,
		AssetID asset, int sel, Color tint = ColorName::WHITE)
	{
		if(selected == sel)
			drawSelection(iconRectOut);
		cmds.set(BlendMode::PREMULT_ALPHA);
		cmds.setColor(tint);
		basicEffect.setModelView(cmds,
			Mat4::makeTranslate(iconRectOut.pos(LT2DO)));
		cmds.setVertexArray(quad);
		basicEffect.drawSprite(cmds, 0, app().asset(asset));
		basicEffect.setModelView(cmds, Mat4::ident());
	};
	drawIcon(iconRect, iconQuad, AssetID::customize, selCustomize);
	if(isLibrary())
	{
		drawIcon(plusRect, plusQuad, AssetID::plus, selPlus);
		drawIcon(searchRect, searchQuad, AssetID::search, selSearch);
		// gold while the favorites filter is on, dimmed when off
		drawIcon(starRect, starQuad, AssetID::star, selFavorites,
			favoritesOnly ? Color{1.f, .78f, .18f, 1.f}
				: Color{.55f, .55f, .55f, 1.f});
		if(!searchQuery.empty())
		{
			drawRect(searchBarRect, frameColor);
			if(selected == selClearSearch)
				drawSelection(clearSearchRect);
			basicEffect.enableAlphaTexture(cmds);
			searchText.draw(cmds,
				WPt{searchBarRect.x + gap, searchBarRect.yCenter()},
				LC2DO, ColorName::WHITE);
			clearSearchText.draw(cmds,
				WPt{clearSearchRect.xCenter(), clearSearchRect.yCenter()},
				C2DO, ColorName::WHITE);
		}
		// collection chip row (fixed under the header, scrolls
		// sideways on its own; only the selected chip is colored)
		if(chipRowH)
		{
			auto chipRowRect = makeWindowRectRel(
				{rect.x, rect.y + headerH},
				{rect.xSize(), chipRowH});
			cmds.setClipRect(renderer().makeClipRect(window(),
				chipRowRect));
			for(int i = 0; i < int(chips.size()); i++)
			{
				auto cr = chipRect(i);
				if(cr.x2 < rect.x || cr.x > rect.x2)
					continue;
				bool active = chips[i].kind == Chip::Kind::All ?
					selectedCollection.empty() :
					chips[i].kind == Chip::Kind::Collection &&
						chips[i].name == selectedCollection;
				// unified pill shape, same colors on every
				// machine: muted blue-grey when active,
				// near-black grey otherwise, so the row
				// stays quieter than the thumbnails
				auto drawPill = [&](WRect r, Color color)
				{
					int rad = r.ySize() / 2;
					drawRect(makeWindowRectRel(
						{r.x + rad, r.y},
						{r.xSize() - rad * 2, r.ySize()}), color);
					// Partition each semicircular end into
					// contiguous strips that exactly span
					// [r.x, r.x + rad] / [r.x2 - rad, r.x2]:
					// no gaps (dark vertical seams) and no
					// overlaps (double-alpha seams in the
					// selection overlay).
					constexpr int segs = 16;
					for(int sIdx = 0; sIdx < segs; sIdx++)
					{
						int xa = r.x + rad * sIdx / segs;
						int xb = r.x + rad * (sIdx + 1) / segs;
						if(xb <= xa)
							continue;
						float cx = (xa + xb) * .5f - r.x;
						float dx = rad - cx;
						int hh = int(2.f * std::sqrt(
							std::max(0.f, float(rad * rad) - dx * dx)));
						hh = std::min(hh, r.ySize());
						int yOff = (r.ySize() - hh) / 2;
						drawRect(makeWindowRectRel(
							{xa, r.y + yOff},
							{xb - xa, hh}), color);
						int xr = r.x2 - rad * (sIdx + 1) / segs;
						drawRect(makeWindowRectRel(
							{xr, r.y + yOff},
							{xb - xa, hh}), color);
					}
				};
				drawPill(cr, active ? Color{.20f, .30f, .40f, 1.f}
					: Color{.10f, .10f, .12f, 1.f});
				if(selected == selChipBase - i)
					drawPill(cr, hasFocus ?
						Color{.35f, .55f, .75f, .25f} :
						Color{.35f * .25f, .55f * .25f,
							.75f * .25f, .25f});
				if(chips[i].kind == Chip::Kind::Plus)
				{
					// small light-grey + icon on the pill
					int bar = std::max(2, cr.ySize() / 8);
					int len = cr.ySize() / 2;
					drawRect(makeWindowRectRel(
						{cr.xCenter() - len / 2,
							cr.yCenter() - bar / 2},
						{len, bar}),
						Color{.78f, .78f, .80f, 1.f});
					drawRect(makeWindowRectRel(
						{cr.xCenter() - bar / 2,
							cr.yCenter() - len / 2},
						{bar, len}),
						Color{.78f, .78f, .80f, 1.f});
				}
				else if(chips[i].text)
				{
					basicEffect.enableAlphaTexture(cmds);
					chips[i].text->draw(cmds,
						WPt{cr.xCenter(), cr.yCenter()}, C2DO,
						active ? Color{.86f, .91f, .96f}
							: Color{.55f, .55f, .58f});
				}
			}
			cmds.setClipRect(renderer().makeClipRect(window(), rect));
		}
		if(scanning)
		{
			basicEffect.enableAlphaTexture(cmds);
			scanText.draw(cmds,
				WPt{rect.xCenter(), rect.y + contentTop + gap * 2},
				CT2DO, ColorName::WHITE);
		}
	}

	drawScrollContent(cmds);
	cmds.setClipTest(false);
}

void RecentContentView::scrollToSelected()
{
	if(selected < 0 || selected >= displayCount() || !cellH)
		return;
	int row = selected / columns;
	int top = contentTop + gap + row * (cellH + gap);
	int bottom = top + cellH;
	if(top < scrollOffset() + contentTop)
		setScrollOffset(std::max(0, top - contentTop));
	else if(bottom > scrollOffset() + viewRect().ySize())
		setScrollOffset(bottom - viewRect().ySize());
}

void RecentContentView::scrollToEntry(const FS::PathString &path)
{
	for(int i = 0; i < displayCount(); i++)
	{
		if(entries[display[i]].path == path)
		{
			selected = i;
			scrollToSelected();
			postDraw();
			return;
		}
	}
}

void RecentContentView::clearSelection()
{
	cancelLongPress();
	chipLongPressTimer.cancel();
	chipPressed = selNone;
	selected = selNone;
	pressed = selNone;
}

void RecentContentView::onShow()
{
	ScrollView::onShow();
	// textures may have been invalidated while another view was
	// on top (e.g. backgrounded from the customize screen), so
	// rebuild the visible pool instead of trusting compiled flags
	poolStale = true;
	// metadata (favorites/names/covers) may have changed while
	// hidden, e.g. by a Backup Restore
	rebuildEntries();
	refreshSettings();
	prepareDraw();
	postDraw();
}

void RecentContentView::onHide()
{
	ScrollView::onHide();
	cancelLongPress();
	chipLongPressTimer.cancel();
	chipPressed = selNone;
	poolStale = true;
}

void RecentContentView::onAddedToController(ViewController *, const Input::Event &e)
{
	if(e.keyEvent() && !display.empty())
		selected = 0;
}

void RecentContentView::setFocus(bool focused)
{
	hasFocus = focused;
}

void RecentContentView::launchCell(int idx, const Input::Event &e)
{
	auto path = entries[display[idx]].path;
	app().createSystemWithMedia({}, path,
		appContext().fileUriDisplayName(path), e, {}, attachParams(),
		[this](const Input::Event &e)
		{
			// playing moves the entry to the front of Recent
			recentContent.add(app().system());
			app().launchSystem(e);
		});
}

void RecentContentView::openCustomize(const Input::Event &e)
{
	pushAndShow(makeView<RecentGridCustomizeView>(recentContent, isLibrary(),
		[this](const Input::Event &e, View &customizeView)
		{
			confirmClear(e, &customizeView);
		}), e);
}

void RecentContentView::confirmClear(const Input::Event &e, View *customizeView)
{
	if(entries.empty())
		return;
	pushAndShowModal(makeView<YesNoAlertView>(
		isLibrary() ? "Really clear the library?" : "Really clear the list?",
		YesNoAlertView::Delegates
		{
			.onYes = [this, customizeView]
			{
				if(isLibrary())
				{
					app().libraryContent.clear();
				}
				else
					recentContent.clear();
				app().saveConfig();
				searchQuery.clear();
				searchQuery16.clear();
				favoritesOnly = false;
				selectedCollection.clear();
				rebuildEntries();
				selected = selNone;
				setScrollOffset(0);
				// back to the grid (now showing its empty state)
				if(customizeView)
					customizeView->dismiss();
				place();
				prepareDraw();
				postDraw();
			}
		}), e);
}

void RecentContentView::startLongPress(int idx, const Input::Event &e)
{
	longPressIdx = idx;
	longPressPath = entries[display[idx]].path;
	longPressName = entries[display[idx]].name;
	longPressEvent = e;
	longPressTimer.runIn(Milliseconds{500});
}

void RecentContentView::cancelLongPress()
{
	longPressTimer.cancel();
	longPressIdx = selNone;
}

namespace
{

// Long-press entry menu: a plain alert list whose items run
// their callback after the menu dismisses (same shape as the
// Library add menu below).
class EntryMenuView : public AlertView, public EmuAppHelper
{
public:
	struct Item
	{
		std::string label;
		std::function<void(const Input::Event &)> onSelect;
	};

	EntryMenuView(ViewAttachParams attach, std::string title,
		std::vector<Item> items):
		AlertView{attach, std::move(title), items.size()},
		callbacks{std::move(items)}
	{
		for(size_t i = 0; i < callbacks.size(); i++)
		{
			item.emplace_back(callbacks[i].label.c_str(), attach,
				[this, i](const Input::Event &e)
				{
					// Run the callback first, then let
					// BaseAlertView dismiss this menu (the
					// delegate's auto-true return). Dismissing
					// here first destroyed this view, and the
					// outer dismiss then ran on the freed
					// object: when the callback pushed a new
					// view into the recycled allocation, the
					// pointer matched that view and it was
					// popped again immediately (the Collections
					// dialog never appeared).
					auto callback = callbacks[i].onSelect;
					callback(e);
				});
		}
	}

private:
	std::vector<Item> callbacks;
};


// Collections checklist dialog: checked collections first, the
// list scrolls inside a height-capped frame, and "+ New
// Collection" / "Done" stay fixed at the bottom however many
// collections exist. Toggling applies immediately and shows in
// the checkbox only -- no toast per toggle.
class CollectionsDialogView : public View
{
public:
	struct Row
	{
		std::string name;
		bool checked{};
		std::unique_ptr<Gfx::Text> text;
	};

	CollectionsDialogView(ViewAttachParams attach, std::string title,
		std::vector<std::pair<std::string, bool>> rows_,
		std::function<void(const std::string &, bool)> onToggle_,
		std::function<void()> onNew_,
		std::function<void()> onClose_):
		View{attach},
		titleText{attach.rendererTask, toUTF16String(title),
			&attach.viewManager.defaultBoldFace},
		newText{attach.rendererTask, u"+ New Collection",
			&attach.viewManager.defaultFace},
		doneText{attach.rendererTask, u"Done",
			&attach.viewManager.defaultFace},
		emptyText{attach.rendererTask, u"No collections yet",
			&attach.viewManager.defaultFace},
		quad{attach.rendererTask, {.size = 1}},
		onToggle{std::move(onToggle_)},
		onNew{std::move(onNew_)},
		onClose{std::move(onClose_)}
	{
		quad.write(0, {.bounds = {{}, {1, 1}}});
		for(auto &[name, checked] : rows_)
		{
			Row row;
			row.name = name;
			row.checked = checked;
			row.text = std::make_unique<Gfx::Text>(
				attach.rendererTask, toUTF16String(rowLabel(row)),
				&attach.viewManager.defaultFace);
			rows.push_back(std::move(row));
		}
	}

	void place() override
	{
		auto rect = viewRect();
		if(rect.xSize() <= 0 || rect.ySize() <= 0)
			return;
		int fontH = manager().defaultFace.nominalHeight();
		gap = std::max(4, fontH / 3);
		rowH = fontH * 2;
		int frameW = std::min(rect.xSize() * 17 / 20, fontH * 24);
		int maxRows = std::max(1,
			(rect.ySize() * 9 / 10 - rowH * 2) / rowH);
		visibleRows = std::clamp(int(rows.size()), 1,
			std::min(8, maxRows));
		int frameH = rowH * (visibleRows + 2);
		frame = makeWindowRectRel(
			{rect.xCenter() - frameW / 2,
				rect.yCenter() - frameH / 2},
			{frameW, frameH});
		titleText.compile({.maxLineSize = frameW - gap * 2});
		newText.compile();
		doneText.compile();
		emptyText.compile();
		for(auto &row : rows)
			row.text->compile({.maxLineSize = frameW - gap * 2});
		clampScroll();
	}

	void prepareDraw() override
	{
		titleText.makeGlyphs();
		newText.makeGlyphs();
		doneText.makeGlyphs();
		emptyText.makeGlyphs();
		for(auto &row : rows)
			row.text->makeGlyphs();
	}

	void draw(Gfx::RendererCommands &__restrict__ cmds,
		ViewDrawParams = {}) const override
	{
		using namespace IG::Gfx;
		auto &basicEffect = cmds.basicEffect();
		auto drawRect = [&](WRect r, Color color)
		{
			cmds.set(BlendMode::ALPHA);
			cmds.setColor(color);
			basicEffect.disableTexture(cmds);
			basicEffect.setModelView(cmds,
				Mat4::makeTranslateScale(r));
			cmds.drawQuad(quad, 0);
			basicEffect.setModelView(cmds, Mat4::ident());
		};
		drawRect(frame, Color{.10f, .10f, .12f, .95f});
		drawRect(makeWindowRectRel(frame.pos(LT2DO),
			{frame.xSize(), rowH}), Color{.25f, .25f, .30f, .95f});
		basicEffect.enableAlphaTexture(cmds);
		titleText.draw(cmds,
			WPt{frame.x + gap, frame.y + rowH / 2}, LC2DO,
			ColorName::WHITE);
		// scrolling checklist
		auto listRect = makeWindowRectRel(
			{frame.x, frame.y + rowH},
			{frame.xSize(), rowH * visibleRows});
		cmds.setClipRect(renderer().makeClipRect(window(), listRect));
		cmds.setClipTest(true);
		if(rows.empty())
		{
			basicEffect.enableAlphaTexture(cmds);
			emptyText.draw(cmds,
				WPt{frame.x + gap, listRect.y + rowH / 2}, LC2DO,
				Color{.55f, .55f, .55f});
		}
		for(int i = 0; i < int(rows.size()); i++)
		{
			auto rr = rowRect(i);
			if(rr.y2 < listRect.y || rr.y > listRect.y2)
				continue;
			if(i == selected)
				drawRect(rr, Color{.2f, .71f, .9f, 1.f / 3.f});
			basicEffect.enableAlphaTexture(cmds);
			rows[i].text->draw(cmds,
				WPt{frame.x + gap, rr.yCenter()}, LC2DO,
				ColorName::WHITE);
		}
		cmds.setClipTest(false);
		// fixed bottom bar
		auto bottomRect = makeWindowRectRel(
			{frame.x, frame.y2 - rowH}, {frame.xSize(), rowH});
		drawRect(bottomRect, Color{.16f, .16f, .20f, .95f});
		if(selected == int(rows.size()))
			drawRect(makeWindowRectRel(bottomRect.pos(LT2DO),
				{bottomRect.xSize() / 2, rowH}),
				Color{.2f, .71f, .9f, 1.f / 3.f});
		if(selected == int(rows.size()) + 1)
			drawRect(makeWindowRectRel(
				{bottomRect.xCenter(), bottomRect.y},
				{bottomRect.xSize() / 2, rowH}),
				Color{.2f, .71f, .9f, 1.f / 3.f});
		basicEffect.enableAlphaTexture(cmds);
		newText.draw(cmds,
			WPt{frame.x + gap, bottomRect.yCenter()}, LC2DO,
			Color{.45f, .70f, 1.f});
		doneText.draw(cmds,
			WPt{frame.x2 - gap, bottomRect.yCenter()}, RC2DO,
			Color{.45f, .70f, 1.f});
	}

	bool inputEvent(const Input::Event &e,
		ViewInputEventParams = {}) override
	{
		auto motionEv = e.motionEvent();
		if(motionEv && motionEv->isPointer() &&
			(motionEv->key() & Input::Pointer::LBUTTON))
		{
			auto pos = motionEv->pos();
			if(motionEv->pushed())
			{
				pressedPos = pos;
				dragStartY = pos.y;
				dragStartScroll = scrollY;
				dragged = false;
				pressed = true;
				return true;
			}
			if(!pressed)
				return true;
			if(motionEv->isOff())
			{
				pressed = false;
				if(dragged || motionEv->canceled())
					return true;
				if(!frame.overlaps(pos))
				{
					close();
					return true;
				}
				if(pos.y >= frame.y2 - rowH)
				{
					if(pos.x < frame.xCenter())
						newCollection();
					else
						close();
					return true;
				}
				int i = rowAtPoint(pos);
				if(i >= 0)
					toggle(i);
				return true;
			}
			if(motionEv->moved())
			{
				int dy = pos.y - dragStartY;
				if(std::abs(dy) > gap)
					dragged = true;
				if(dragged)
				{
					scrollY = dragStartScroll - dy;
					clampScroll();
					postDraw();
				}
				return true;
			}
			return true;
		}
		auto keyEv = e.keyEvent();
		if(!keyEv)
			return false;
		int count = int(rows.size()) + 2; // rows + New + Done
		if(keyEv->pushed(Input::DefaultKey::CANCEL))
		{
			close();
			return true;
		}
		if(keyEv->pushed(Input::DefaultKey::UP))
		{
			selected = selected <= 0 ? count - 1 : selected - 1;
			ensureVisible();
			postDraw();
			return true;
		}
		if(keyEv->pushed(Input::DefaultKey::DOWN))
		{
			selected = selected < 0 ? 0 : (selected + 1) % count;
			ensureVisible();
			postDraw();
			return true;
		}
		if(keyEv->pushed(Input::DefaultKey::LEFT) ||
			keyEv->pushed(Input::DefaultKey::RIGHT))
		{
			if(selected == int(rows.size()))
				selected++;
			else if(selected == int(rows.size()) + 1)
				selected--;
			postDraw();
			return true;
		}
		if(keyEv->pushed(Input::DefaultKey::CONFIRM))
		{
			if(selected >= 0 && selected < int(rows.size()))
				toggle(selected);
			else if(selected == int(rows.size()))
				newCollection();
			else if(selected == int(rows.size()) + 1)
				close();
			return true;
		}
		return false;
	}

private:
	std::vector<Row> rows;
	Gfx::Text titleText;
	Gfx::Text newText;
	Gfx::Text doneText;
	Gfx::Text emptyText;
	Gfx::IQuads quad;
	std::function<void(const std::string &, bool)> onToggle;
	std::function<void()> onNew;
	std::function<void()> onClose;
	WRect frame{};
	int gap{};
	int rowH{};
	int visibleRows{1};
	int scrollY{};
	int selected{-1};
	bool pressed{};
	bool dragged{};
	WPt pressedPos{};
	int dragStartY{};
	int dragStartScroll{};

	static std::string rowLabel(const Row &row)
	{
		return std::format("{} {}", row.checked ? "[x]" : "[ ]",
			row.name);
	}

	WRect rowRect(int i) const
	{
		return makeWindowRectRel(
			{frame.x, frame.y + rowH + i * rowH - scrollY},
			{frame.xSize(), rowH});
	}

	int rowAtPoint(WPt pos) const
	{
		if(pos.x < frame.x || pos.x >= frame.x2 ||
			pos.y < frame.y + rowH ||
			pos.y >= frame.y + rowH * (visibleRows + 1))
			return -1;
		int i = (pos.y - frame.y - rowH + scrollY) / rowH;
		return i >= 0 && i < int(rows.size()) ? i : -1;
	}

	void clampScroll()
	{
		int maxScroll = std::max(0,
			(int(rows.size()) - visibleRows) * rowH);
		scrollY = std::clamp(scrollY, 0, maxScroll);
	}

	void ensureVisible()
	{
		if(selected < 0 || selected >= int(rows.size()))
			return;
		if(selected * rowH < scrollY)
			scrollY = selected * rowH;
		else if((selected + 1) * rowH > scrollY + visibleRows * rowH)
			scrollY = (selected + 1) * rowH - visibleRows * rowH;
		clampScroll();
	}

	void toggle(int i)
	{
		rows[i].checked = !rows[i].checked;
		rows[i].text->resetString(toUTF16String(rowLabel(rows[i])));
		rows[i].text->compile(
			{.maxLineSize = frame.xSize() - gap * 2});
		rows[i].text->makeGlyphs();
		selected = i;
		if(onToggle)
			onToggle(rows[i].name, rows[i].checked);
		postDraw();
	}

	void newCollection()
	{
		auto callback = onNew;
		dismiss();
		if(callback)
			callback();
	}

	void close()
	{
		auto callback = onClose;
		dismiss();
		if(callback)
			callback();
	}
};

} // namespace

// Long-press timer fired with the finger still down: open the
// entry menu. The release that follows goes to the modal dialog
// (whose menu has no selection yet, so it cannot activate an
// item by itself), and pressed is cleared so the tap-to-launch
// path can never fire for this press either.
void RecentContentView::openEntryMenu()
{
	longPressFired = true;
	pressed = selNone;
	auto path = longPressPath;
	auto name = longPressName;
	auto event = longPressEvent;
	longPressIdx = selNone;
	// the list may have changed under the press (scan/add/clear);
	// only open the menu for an entry that is still displayed
	int idx = selNone;
	for(int i = 0; i < displayCount(); i++)
	{
		if(entries[display[i]].path == path)
		{
			idx = i;
			break;
		}
	}
	if(idx == selNone)
		return;
	selected = idx;
	postDraw();
	auto &entry = entries[display[idx]];
	bool pro = isPro();
	auto proLabel = [pro](const char *label)
	{
		return pro ? std::string{label} :
			std::format("{} (Pro)", label);
	};
	auto gate = [this](const char *feature, auto &&action)
	{
		return [this, feature, action](const Input::Event &e)
		{
			if(!isPro())
			{
				showProFeatureDialog(app(), attachParams(), feature);
				return;
			}
			action(e);
		};
	};
	std::vector<EntryMenuView::Item> items;
	// favorites are free in both packages
	items.push_back({entry.favorite ?
			"Remove Favorite" : "Add Favorite",
		[this, name](const Input::Event &)
			{ toggleFavorite(name); }});
	// collections are free (up to 3 creations; see
	// promptNewCollection for the cap)
	items.push_back({"Collections...",
		[this, name](const Input::Event &e)
			{ openCollectionsDialog(name, e); }});
	items.push_back({proLabel("Rename"),
		gate("Rename", [this, name](const Input::Event &e)
			{ renameEntry(name, e); })});
	items.push_back({proLabel("Change Cover"),
		gate("Custom covers", [this, name](const Input::Event &e)
			{ changeCover(name, e); })});
	if(pro && entry.hasCover)
	{
		items.push_back({"Remove Cover",
			[this, name](const Input::Event &)
			{ removeCover(name); }});
	}
	items.push_back({isLibrary() ? "Remove from Library" :
			"Remove from Recent",
		[this, path, name](const Input::Event &e)
		{ confirmRemove(path, name, e); }});
	auto shown = entry.displayName.size() ? entry.displayName :
		std::string{entry.name};
	pushAndShowModal(makeView<EntryMenuView>(
		truncatedName(shown), std::move(items)), event);
}

void RecentContentView::confirmRemove(const FS::PathString &path,
	const FS::FileString &name, const Input::Event &e)
{
	// keep the entry in the long-press slots: the Yes delegate's
	// inline storage cannot capture the path itself, and the
	// modal dialog keeps any other press from replacing it
	longPressPath = path;
	longPressName = name;
	pushAndShowModal(makeView<YesNoAlertView>(
		std::format("Remove \"{}\" from {}?", truncatedName(name),
			isLibrary() ? "Library" : "Recent"),
		"Remove", "Cancel",
		YesNoAlertView::Delegates
		{
			.onYes = [this] { removeEntry(longPressPath); }
		}), e);
}

void RecentContentView::saveMetaFor(const Entry &entry)
{
	ContentMeta meta;
	meta.favorite = entry.favorite;
	meta.displayName = entry.displayName;
	meta.hasCover = entry.hasCover;
	meta.coverFill = entry.coverFill;
	meta.collections = entry.collections;
	if(!isPro())
	{
		// The free package doesn't apply name/cover metadata, so
		// the entry doesn't carry it; preserve whatever is stored
		// (e.g. restored from a Pro backup) instead of erasing it
		// when a favorite is toggled here. Collections are free
		// and carried by the entry, so they save as-is.
		auto stored = loadAllContentMeta(appContext(),
			system().shortSystemName());
		if(auto it = stored.find(std::string{entry.name});
			it != stored.end())
		{
			meta.displayName = it->second.displayName;
			meta.hasCover = it->second.hasCover;
			meta.coverFill = it->second.coverFill;
		}
	}
	if(!saveContentMeta(appContext(), system().shortSystemName(),
		entry.name, meta))
		app().postErrorMessage("Couldn't save game settings");
}

void RecentContentView::refreshAfterMetaChange(
	const FS::PathString &keepPath)
{
	int sel = selected;
	rebuildEntries(); // re-reads metadata, clears the pool
	if(keepPath.size())
	{
		for(int i = 0; i < displayCount(); i++)
		{
			if(entries[display[i]].path == keepPath)
			{
				sel = i;
				break;
			}
		}
	}
	selected = displayCount() ?
		std::clamp(sel, 0, displayCount() - 1) : selNone;
	place();
	scrollToSelected();
	prepareDraw();
	postDraw();
}

void RecentContentView::toggleFavorite(const FS::FileString &name)
{
	for(auto &entry : entries)
	{
		if(entry.name == name)
		{
			entry.favorite = !entry.favorite;
			saveMetaFor(entry);
			refreshAfterMetaChange(entry.path);
			return;
		}
	}
}

void RecentContentView::renameEntry(const FS::FileString &name,
	const Input::Event &e)
{
	std::string initial;
	FS::PathString path;
	for(auto &entry : entries)
	{
		if(entry.name == name)
		{
			initial = entry.displayName.size() ? entry.displayName :
				std::string{entry.name};
			path = entry.path;
			break;
		}
	}
	pendingMetaName = name;
	pendingMetaPath = path;
	pushAndShowNewCollectTextInputView(attachParams(), e,
		"Display Name", initial.c_str(),
		[this](CollectTextInputView &view, const char *str)
		{
			if(str)
			{
				std::string newName{str};
				// trim surrounding whitespace; empty (or the
				// original name) resets to the content name
				auto first = newName.find_first_not_of(" \t");
				auto last = newName.find_last_not_of(" \t");
				newName = first == std::string::npos ? std::string{} :
					newName.substr(first, last - first + 1);
				if(newName == std::string_view{pendingMetaName})
					newName.clear();
				for(auto &entry : entries)
				{
					if(entry.name == pendingMetaName)
					{
						entry.displayName = newName;
						saveMetaFor(entry);
						break;
					}
				}
				refreshAfterMetaChange(pendingMetaPath);
			}
			view.dismiss();
			return false;
		});
}

void RecentContentView::changeCover(const FS::FileString &name,
	const Input::Event &e)
{
	pendingMetaName = name;
	auto onPicked = [this](CStringView path, std::string_view)
	{
		applyCover(pendingMetaName, path, {});
	};
	if(app().showSystemImagePicker(onPicked))
		return;
	// no system image picker: fall back to the in-app browser,
	// filtered to common image extensions
	auto imageFilter = [](std::string_view filename)
	{
		auto lower = std::string{filename};
		for(auto &c : lower)
			if(c >= 'A' && c <= 'Z')
				c += 'a' - 'A';
		return lower.ends_with(".png") || lower.ends_with(".jpg") ||
			lower.ends_with(".jpeg") || lower.ends_with(".webp") ||
			lower.ends_with(".bmp") || lower.ends_with(".gif");
	};
	auto picker = std::make_unique<FilePicker>(attachParams(),
		FSPicker::Mode::FILE, imageFilter, e);
	picker->setPath(app().contentSearchPath, e);
	picker->setOnSelectPath(
		[onPicked](FSPicker &picker, CStringView path,
			std::string_view displayName, const Input::Event &)
		{
			picker.popTo();
			picker.dismiss();
			onPicked(path, displayName);
		});
	pushAndShow(std::move(picker), e, false);
}

void RecentContentView::applyCover(const FS::FileString &name,
	CStringView imagePath, const Input::Event &e)
{
	// SAF picks decode through ContentResolver.openInputStream()
	// on Android (most tolerant: stream-only providers, EXIF,
	// wide-gamut normalization, down-sampling). Plain paths and
	// any URI the stream decoder rejects fall back to reading
	// the file bytes and decoding those.
	Data::PixmapImage image;
	try
	{
		if(isUri(imagePath))
			image = app().assetManager.pixmapReader.loadUri(imagePath);
		if(!image)
		{
			auto file = appContext().openFileUri(imagePath,
				{.read = true, .accessHint = IOAccessHint::All});
			image = app().assetManager.pixmapReader.load(
				IO{std::move(file)});
		}
	}
	catch(std::exception &err)
	{
		log.error("error opening cover image:{}:{}", imagePath, err.what());
	}
	auto pix = image ? image.pixmapView() : PixmapView{};
	if(!pix || pix.w() <= 0 || pix.h() <= 0)
	{
		app().postErrorMessage("Couldn't load that image");
		return;
	}
	if(!writeContentCover(appContext(), system().shortSystemName(),
		name, pix))
	{
		app().postErrorMessage("Couldn't save cover");
		return;
	}
	// Fill/Fit choice, defaulting by orientation: landscape
	// fills the 4:3 frame, portrait (box art) fits whole so
	// titles are not cropped away
	bool fillDefault = pix.w() >= pix.h();
	FS::PathString path;
	for(auto &entry : entries)
	{
		if(entry.name == name)
		{
			entry.hasCover = true;
			entry.coverFill = fillDefault;
			path = entry.path;
			saveMetaFor(entry);
			break;
		}
	}
	refreshAfterMetaChange(path);
	std::vector<EntryMenuView::Item> items;
	items.push_back({fillDefault ? "Fill (current)" : "Fill",
		[this, name, path](const Input::Event &)
		{
			for(auto &entry : entries)
				if(entry.name == name)
				{
					entry.coverFill = true;
					saveMetaFor(entry);
					break;
				}
			refreshAfterMetaChange(path);
		}});
	items.push_back({fillDefault ? "Fit" : "Fit (current)",
		[this, name, path](const Input::Event &)
		{
			for(auto &entry : entries)
				if(entry.name == name)
				{
					entry.coverFill = false;
					saveMetaFor(entry);
					break;
				}
			refreshAfterMetaChange(path);
		}});
	pushAndShowModal(makeView<EntryMenuView>("Cover Display",
		std::move(items)), e);
}

void RecentContentView::removeCover(const FS::FileString &name)
{
	if(!removeContentCover(appContext(), system().shortSystemName(), name))
	{
		app().postErrorMessage("Couldn't remove cover");
		return;
	}
	FS::PathString path;
	for(auto &entry : entries)
	{
		if(entry.name == name)
		{
			entry.hasCover = false;
			entry.coverFill = false;
			path = entry.path;
			saveMetaFor(entry);
			break;
		}
	}
	refreshAfterMetaChange(path);
}

void RecentContentView::removeEntry(const FS::PathString &path)
{
	// list entry only: the ROM/content file is never deleted
	bool removed = isLibrary() ? app().libraryContent.remove(path)
		: recentContent.remove(path);
	if(!removed)
		return;
	app().saveConfig();
	int sel = selected;
	rebuildEntries(); // keeps the search filter, clears the pool
	selected = displayCount() ?
		std::clamp(sel, 0, displayCount() - 1) : selNone;
	place();
	prepareDraw();
	postDraw();
}

void RecentContentView::rebuildChips()
{
	bool pro = isPro();
	std::string sig = pro ? "pro" : "free";
	for(auto &name : collectionNames)
		sig += "\n" + name;
	if(sig != chipSig)
	{
		chipSig = sig;
		chips.clear();
		auto addChip = [this](Chip::Kind kind, std::string name,
			std::string label)
		{
			Chip chip;
			chip.kind = kind;
			chip.name = std::move(name);
			chip.text = std::make_unique<Gfx::Text>(
				attachParams().rendererTask,
				toUTF16String(label),
				&manager().defaultFace);
			chip.text->compile();
			chips.push_back(std::move(chip));
		};
		// "All" + existing collections + a small fixed + at
		// the row's right end (create; free package capped
		// at 3 collections)
		addChip(Chip::Kind::All, {}, "All");
		for(auto &name : collectionNames)
			addChip(Chip::Kind::Collection, name,
				truncatedName(name));
		addChip(Chip::Kind::Plus, {}, "+");
	}
	// geometry every place(): font/gap may change on rotation
	int fontH = manager().defaultFace.nominalHeight();
	int x = gap;
	for(auto &chip : chips)
	{
		if(chip.kind == Chip::Kind::Plus)
		{
			// fixed at the right end, outside the scroll area
			// (visual size unchanged; only the hit area in
			// chipAtPoint is larger than the pill)
			chip.w = fontH * 6 / 5;
			chip.x = 0;
			continue;
		}
		chip.w = std::max(fontH * 5 / 2,
			(chip.text ? chip.text->width() : 0) + gap * 2);
		chip.x = x;
		x += chip.w + gap;
	}
	chipContentW = x;
	int plusReserve = fontH * 6 / 5 + gap * 2;
	chipScrollMax = std::max(0,
		chipContentW - (viewRect().xSize() - plusReserve));
	chipScrollX = std::clamp(chipScrollX, 0, chipScrollMax);
}

WRect RecentContentView::chipRect(int idx) const
{
	auto rect = viewRect();
	// pill is one step shorter than the row; the hit area
	// still spans the full row height (see chipAtPoint)
	int chipH = chipRowH * 5 / 8;
	int x = chips[idx].kind == Chip::Kind::Plus ?
		rect.x2 - gap - chips[idx].w :
		rect.x + chips[idx].x - chipScrollX;
	return makeWindowRectRel(
		{x, rect.y + headerH + (chipRowH - chipH) / 2},
		{chips[idx].w, chipH});
}

int RecentContentView::chipAtPoint(WPt pos) const
{
	auto rect = viewRect();
	if(!chipRowH || pos.y < rect.y + headerH ||
		pos.y >= rect.y + headerH + chipRowH)
		return -1;
	for(int i = 0; i < int(chips.size()); i++)
		if(chips[i].kind == Chip::Kind::Plus)
		{
			// The + hit area spans the full chip-row height
			// (the y range checked above, so it never reaches
			// up into the header/customize button) and extends
			// a gap left of the pill and out to the right edge.
			// That strip is reserved for the + (see
			// plusReserve), so no scrollable chip underneath
			// loses its tap to it.
			auto cr = chipRect(i);
			if(pos.x >= cr.x - gap && pos.x < rect.x2)
				return i;
		}
	for(int i = 0; i < int(chips.size()); i++)
	{
		// hit area spans the full row height so the smaller
		// pill stays easy to tap
		auto cr = chipRect(i);
		if(pos.x >= cr.x && pos.x < cr.x2)
			return i;
	}
	return -1;
}

void RecentContentView::selectChip(int idx, const Input::Event &e)
{
	if(idx < 0 || idx >= int(chips.size()))
		return;
	auto &chip = chips[idx];
	if(chip.kind == Chip::Kind::Plus)
	{
		promptNewCollection(e, false);
		return;
	}
	selectedCollection = chip.kind == Chip::Kind::All ?
		std::string{} : chip.name;
	rebuildDisplay();
	selected = selChipBase - idx;
	setScrollOffset(0);
	place();
	prepareDraw();
	postDraw();
}

// Chip long-press: rename / delete that collection. Games in it
// are never touched beyond losing the membership on delete.
void RecentContentView::openChipMenu()
{
	chipLongPressFired = true;
	chipPressed = selNone;
	int idx = chipLongPressIdx;
	chipLongPressIdx = selNone;
	if(idx < 0 || idx >= int(chips.size()) ||
		chips[idx].kind != Chip::Kind::Collection)
		return;
	auto name = chips[idx].name;
	auto event = chipLongPressEvent;
	std::vector<EntryMenuView::Item> items;
	items.push_back({"Rename Collection",
		[this, name](const Input::Event &e)
		{ renameCollection(name, e); }});
	items.push_back({"Delete Collection",
		[this, name](const Input::Event &e)
		{ confirmDeleteCollection(name, e); }});
	pushAndShowModal(makeView<EntryMenuView>(
		truncatedName(name), std::move(items)), event);
}

void RecentContentView::openCollectionsDialog(
	const FS::FileString &name, const Input::Event &e)
{
	std::string shown{std::string_view{name}};
	std::vector<std::string> memberOf;
	for(auto &entry : entries)
	{
		if(entry.name == name)
		{
			if(entry.displayName.size())
				shown = entry.displayName;
			memberOf = entry.collections;
			break;
		}
	}
	// checked collections first, chip order inside each group
	std::vector<std::pair<std::string, bool>> rows;
	for(bool checkedPass : {true, false})
		for(auto &col : collectionNames)
		{
			bool member = std::find(memberOf.begin(),
				memberOf.end(), col) != memberOf.end();
			if(member == checkedPass)
				rows.emplace_back(col, member);
		}
	pushAndShowModal(makeView<CollectionsDialogView>(
		std::format("{} - Collections", truncatedName(shown)),
		std::move(rows),
		[this, name](const std::string &col, bool member)
		{ setMembership(name, col, member); },
		[this, name]()
		{
			pendingMetaName = name;
			promptNewCollection({}, true);
		},
		[this, name]()
		{
			FS::PathString path;
			for(auto &entry : entries)
				if(entry.name == name)
				{
					path = entry.path;
					break;
				}
			refreshAfterMetaChange(path);
		}), e);
}

void RecentContentView::setMembership(const FS::FileString &name,
	const std::string &collection, bool member)
{
	for(auto &entry : entries)
	{
		if(entry.name != name)
			continue;
		auto it = std::find(entry.collections.begin(),
			entry.collections.end(), collection);
		if(member && it == entry.collections.end())
			entry.collections.push_back(collection);
		else if(!member && it != entry.collections.end())
			entry.collections.erase(it);
		else
			return;
		// saved immediately; the grid refreshes when the
		// dialog closes, and no toast is shown per toggle
		saveMetaFor(entry);
		return;
	}
}

void RecentContentView::promptNewCollection(const Input::Event &e,
	bool forGame)
{
	// Free package: up to 3 collections. Restored extras stay
	// usable, but creating another waits until the count drops
	// below 3 (or the Pro version, which is unlimited).
	if(!isPro() && collectionNames.size() >= 3)
	{
		if(forGame)
			openCollectionsDialog(pendingMetaName, {});
		showProFeatureDialog(app(), attachParams(),
			"More than 3 collections");
		return;
	}
	pendingNewForGame = forGame;
	pushAndShowNewCollectTextInputView(attachParams(), e,
		"New Collection", "",
		[this](CollectTextInputView &view, const char *str)
		{
			std::string name = str ? trimmed(str) : std::string{};
			view.dismiss();
			if(name.empty())
			{
				if(pendingNewForGame)
					openCollectionsDialog(pendingMetaName, {});
				return false;
			}
			auto lower = name;
			for(auto &c : lower)
				if(c >= 'A' && c <= 'Z')
					c += 'a' - 'A';
			if(lower == "all")
			{
				app().postErrorMessage(
					"\"All\" is reserved");
				if(pendingNewForGame)
					openCollectionsDialog(pendingMetaName, {});
				return false;
			}
			createCollection(name);
			if(pendingNewForGame)
			{
				setMembership(pendingMetaName, name, true);
				openCollectionsDialog(pendingMetaName, {});
			}
			// from the chip-row +: stay on the current filter,
			// the new collection starts empty
			return false;
		});
}

void RecentContentView::createCollection(std::string name)
{
	if(std::find(collectionNames.begin(), collectionNames.end(),
		name) == collectionNames.end())
	{
		collectionNames.push_back(name);
		saveCollectionNames();
	}
	rebuildEntries();
	place();
	prepareDraw();
	postDraw();
}

bool RecentContentView::saveCollectionNames()
{
	if(saveCollectionDefinitions(appContext(),
		system().shortSystemName(), collectionNames))
		return true;
	app().postErrorMessage("Couldn't save collections");
	return false;
}

void RecentContentView::renameCollection(const std::string &oldName,
	const Input::Event &e)
{
	pendingCollection = oldName;
	pushAndShowNewCollectTextInputView(attachParams(), e,
		"Rename Collection", oldName.c_str(),
		[this](CollectTextInputView &view, const char *str)
		{
			std::string name = str ? trimmed(str) : std::string{};
			view.dismiss();
			if(name.size() && name != pendingCollection)
			{
				auto lower = name;
				for(auto &c : lower)
					if(c >= 'A' && c <= 'Z')
						c += 'a' - 'A';
				if(lower == "all")
					app().postErrorMessage(
						"\"All\" is reserved");
				else
					applyCollectionRename(pendingCollection,
						name);
			}
			return false;
		});
}

void RecentContentView::applyCollectionRename(
	const std::string &oldName, std::string newName)
{
	// renaming onto an existing collection merges the two
	bool merging = std::find(collectionNames.begin(),
		collectionNames.end(), newName) != collectionNames.end();
	for(auto &col : collectionNames)
		if(col == oldName)
			col = newName;
	if(merging)
	{
		auto it = std::find(collectionNames.begin(),
			collectionNames.end(), newName);
		collectionNames.erase(
			std::remove(std::next(it), collectionNames.end(),
				newName),
			collectionNames.end());
	}
	saveCollectionNames();
	// rewrite memberships in every stored .meta, including
	// games not currently in the Library/Recent list
	auto meta = loadAllContentMeta(appContext(),
		system().shortSystemName());
	for(auto &[game, m] : meta)
	{
		bool changed = false;
		for(auto &col : m.collections)
			if(col == oldName)
			{
				col = newName;
				changed = true;
			}
		if(!changed)
			continue;
		std::sort(m.collections.begin(), m.collections.end());
		m.collections.erase(std::unique(m.collections.begin(),
			m.collections.end()), m.collections.end());
		saveContentMeta(appContext(), system().shortSystemName(),
			game, m);
	}
	if(selectedCollection == oldName)
		selectedCollection = newName;
	rebuildEntries();
	place();
	prepareDraw();
	postDraw();
}

void RecentContentView::confirmDeleteCollection(
	const std::string &name, const Input::Event &e)
{
	pendingCollection = name;
	pushAndShowModal(makeView<YesNoAlertView>(
		std::format("Delete collection \"{}\"?",
			truncatedName(name)),
		"Delete", "Cancel",
		YesNoAlertView::Delegates
		{
			.onYes = [this] { deleteCollection(pendingCollection); }
		}), e);
}

void RecentContentView::deleteCollection(const std::string &name)
{
	// definition and memberships go; the games themselves and
	// their other metadata stay
	collectionNames.erase(std::remove(collectionNames.begin(),
		collectionNames.end(), name), collectionNames.end());
	saveCollectionNames();
	auto meta = loadAllContentMeta(appContext(),
		system().shortSystemName());
	for(auto &[game, m] : meta)
	{
		auto it = std::remove(m.collections.begin(),
			m.collections.end(), name);
		if(it == m.collections.end())
			continue;
		m.collections.erase(it, m.collections.end());
		saveContentMeta(appContext(), system().shortSystemName(),
			game, m);
	}
	if(selectedCollection == name)
		selectedCollection.clear();
	rebuildEntries();
	place();
	prepareDraw();
	postDraw();
}

namespace
{

class LibraryAddMenuView : public AlertView, public EmuAppHelper
{
public:
	LibraryAddMenuView(ViewAttachParams attach,
		std::function<void(const Input::Event &)> onScanFolder_,
		std::function<void(const Input::Event &)> onAddFiles_):
		AlertView{attach, "Add to Library", 2},
		onScanFolder{std::move(onScanFolder_)},
		onAddFiles{std::move(onAddFiles_)}
	{
		// diag47 ROOT CAUSE: these items dismiss() themselves and
		// then launch the system picker, but a void select delegate
		// auto-returns true, so BaseAlertView's select handler
		// called dismiss() a second time on the already-destroyed
		// alert view. The freed memory is reused by picker-launch
		// allocations (logcat: controller_ field held UTF-16
		// "app." from the package name), so the second dismiss
		// segfaulted in View::dismiss at picker transition --
		// intermittently, depending on heap reuse. Return false
		// to tell BaseAlertView the view is already dismissed.
		item.emplace_back("Scan Folder", attach,
			[this](View &, const Input::Event &e)
			{
				auto callback = onScanFolder;
				dismiss();
				callback(e);
				return false;
			});
		item.emplace_back("Add Files", attach,
			[this](View &, const Input::Event &e)
			{
				auto callback = onAddFiles;
				dismiss();
				callback(e);
				return false;
			});
	}

private:
	std::function<void(const Input::Event &)> onScanFolder;
	std::function<void(const Input::Event &)> onAddFiles;
};

std::string gamesWord(size_t n)
{
	return n == 1 ? "game" : "games";
}

} // namespace

void RecentContentView::openAddMenu(const Input::Event &e)
{
	if(scanning)
	{
		app().postMessage(2, false, "Scanning…");
		return;
	}
	pushAndShowModal(makeView<LibraryAddMenuView>(
		[this](const Input::Event &e) { scanFolder(e); },
		[this](const Input::Event &e) { addFiles(e); }), e);
}

void RecentContentView::scanFolder(const Input::Event &e)
{
	if(scanning)
		return;
	FilePicker::selectDirectory(attachParams(), e, "",
		[this, self = static_cast<const void*>(this)](CStringView path, std::string_view)
		{
			if(!liveRecentViews().contains(self)) // diag43
				return;
			startScan(std::string{path});
		});
}

void RecentContentView::addFiles(const Input::Event &e)
{
	if(scanning)
		return;
	auto onPicked = [this, self = static_cast<const void*>(this)](
		CStringView path, std::string_view displayName)
	{
		if(!liveRecentViews().contains(self)) // diag43: view died while picker was open
			return;
		appContext().pickerBreadcrumb("onPicked-entry"); // diag41
		if(!EmuApp::hasArchiveExtension(displayName) &&
			!AppMeta::defaultFsFilter(displayName))
		{
			appContext().pickerBreadcrumb("onPicked-invalid-extension"); // diag43: terminal stage
			app().postErrorMessage("File doesn't have a valid extension");
			return;
		}
		if(displayName.empty()) // diag43: provider gave no name; use path tail
		{
			auto tail = std::string_view{path};
			if(auto pos = tail.find_last_of("/%"); pos != std::string_view::npos)
				tail.remove_prefix(pos + 1);
			displayName = tail;
		}
		std::vector<LibraryContentInfo> added;
		added.push_back({FS::PathString{path},
			FS::FileString{withoutDotExtension(displayName)}});
		// diag46: merge on a later main-thread turn, after the
		// resumed window has drawn at least once. The result is
		// already deferred past onResume (diag43), but merge ->
		// rebuildEntries -> prepareDraw -> toast still ran in the
		// same turn that recreated the surface, doing GL glyph /
		// texture work against it. Open Content's Browse For File
		// (which does not crash) only launches content from its
		// result handler and never touches the library grid.
		appContext().pickerBreadcrumb("merge-deferred"); // diag46
		// single-pointer capture for DelegateFunc's inline storage
		struct DeferredMerge
		{
			RecentContentView *view;
			const void *self;
			std::vector<LibraryContentInfo> added;
		};
		auto state = std::make_shared<DeferredMerge>(
			DeferredMerge{this, self, std::move(added)});
		appContext().runOnMainThread(
			[state](ApplicationContext ctx)
			{
				if(!liveRecentViews().contains(state->self))
					return;
				ctx.pickerBreadcrumb("merge-deferred-run"); // diag46
				state->view->mergeIntoLibrary(
					std::move(state->added), false);
			});
	};
	// diag46: no pre-picker cache freeing. diag41 freed the glyph
	// caches, destroyed the cell pool and purged the heap
	// (mallopt M_PURGE) before opening the picker to survive
	// backgrounding; Open Content's Browse For File does none of
	// that and does not crash, while Add Files dies during the
	// picker stay (diag45 log: picker-launch, one heartbeat, then
	// a fresh process with no onActivityResult). Freeing GL
	// glyph textures and purging heap pages right before the
	// surface is torn down is the prime suspect, so match the
	// Browse path: open the picker and touch nothing.
	// Purpose is also dropped to match Browse For File exactly;
	// the pending delegate stays because there is no FSPicker on
	// top to receive the DocumentPickerEvent.
	if(app().showSystemDocumentPicker(onPicked))
		return;
	// no system file picker: fall back to the in-app browser
	auto picker = std::make_unique<FilePicker>(attachParams(),
		FSPicker::Mode::FILE, AppMeta::defaultFsFilter, e);
	picker->setPath(app().contentSearchPath, e);
	picker->setOnSelectPath(
		[onPicked](FSPicker &picker, CStringView path,
			std::string_view displayName, const Input::Event &)
		{
			picker.popTo();
			picker.dismiss();
			onPicked(path, displayName);
		});
	pushAndShow(std::move(picker), e, false);
}

void RecentContentView::startScan(std::string folderPath)
{
	scanning = true;
	scanFound.store(0, std::memory_order_relaxed);
	scanResult.clear();
	scanText.resetString("Scanning… 0 found");
	scanText.compile();
	postDraw();
	auto ctx = appContext();
	bool showHidden = app().showHiddenFilesInPicker;
	scanThread.reset([this, ctx, showHidden](
		WorkThread::Context threadCtx, const std::string &root)
	{
		std::vector<LibraryContentInfo> found;
		std::vector<std::string> dirs{root};
		// single-pointer capture for DirectoryEntryDelegate's
		// 24-byte inline storage
		struct ScanState
		{
			RecentContentView *view;
			WorkThread::Context *threadCtx;
			std::vector<LibraryContentInfo> *found;
			std::vector<std::string> *dirs;
			bool showHidden;
		} state{this, &threadCtx, &found, &dirs, showHidden};
		while(!dirs.empty() && !threadCtx.stop)
		{
			auto dir = std::move(dirs.back());
			dirs.pop_back();
			try
			{
				ctx.forEachInDirectoryUri(dir.c_str(),
					[state = &state](const FS::directory_entry &entry)
					{
						if(state->threadCtx->stop)
							return false;
						auto name = entry.name();
						if(!state->showHidden && name.starts_with('.'))
							return true;
						if(entry.type() == FS::file_type::directory)
						{
							state->dirs->emplace_back(entry.path());
						}
						else if(EmuApp::hasArchiveExtension(name) ||
							AppMeta::defaultFsFilter(name))
						{
							state->found->push_back({entry.path(),
								FS::FileString{withoutDotExtension(name)}});
							auto n = state->view->scanFound.fetch_add(1,
								std::memory_order_relaxed) + 1;
							if(n % 50 == 0)
								state->view->scanEvent.notify();
						}
						return true;
					});
			}
			catch(...)
			{
				// unreadable subfolder: skip it, keep scanning
			}
		}
		if(threadCtx.stop.isQuitting())
			return;
		scanResult = std::move(found);
		threadCtx.finishedWork();
		scanEvent.notify();
	}, std::move(folderPath));
}

void RecentContentView::finishScan()
{
	scanning = false;
	mergeIntoLibrary(std::move(scanResult), true);
	scanResult.clear();
}

void RecentContentView::mergeIntoLibrary(
	std::vector<LibraryContentInfo> newEntries, bool fromScan)
{
	// diag41: adding to the library must never take the app down
	try
	{
	size_t found = newEntries.size();
	// diag45: duplicate/empty-library branches are reported crash
	// triggers on device, so record each merge stage
	appContext().pickerBreadcrumb(std::format(
		"merge-entry found={} fromScan={} librarySize={} displayCount={}",
		found, fromScan ? 1 : 0, app().libraryContent.size(),
		displayCount()).c_str());
	auto result = app().libraryContent.merge(std::move(newEntries));
	appContext().pickerBreadcrumb(std::format(
		"merge-result added={} duplicates={} repointed={}",
		result.added, result.duplicates,
		result.repointed).c_str()); // diag45
	app().saveConfig();
	appContext().pickerBreadcrumb("merge-done"); // diag41
	// land back on the grid with the new games visible: clear any
	// search filter and scroll to the first added entry
	searchQuery.clear();
	searchQuery16.clear();
	favoritesOnly = false;
	selectedCollection.clear();
	rebuildEntries();
	appContext().pickerBreadcrumb("merge-rebuild-done"); // diag45
	place();
	if(result.added)
		scrollToEntry(result.firstAdded.path);
	// build the visible cells now: prepareDraw() does not run
	// again on its own while this view stays on screen, so
	// without this the first frames show empty color blocks
	appContext().pickerBreadcrumb("merge-prepareDraw-entry"); // diag45
	prepareDraw();
	appContext().pickerBreadcrumb("prepareDraw-done"); // diag41
	postDraw();
	appContext().pickerBreadcrumb("merge-message-entry"); // diag45
	if(fromScan)
	{
		if(result.duplicates)
			app().postMessage(4, false, std::format(
				"Found {} {} ({} already in library)",
				found, gamesWord(found), result.duplicates));
		else
			app().postMessage(4, false, std::format(
				"Found {} {}", found, gamesWord(found)));
	}
	else if(result.added)
	{
		if(result.duplicates)
			app().postMessage(4, false, std::format(
				"Added {} {} ({} already in library)",
				result.added, gamesWord(result.added), result.duplicates));
		else
			app().postMessage(4, false, std::format(
				"Added {} {}", result.added, gamesWord(result.added)));
	}
	else
	{
		app().postMessage(4, false, "Already in library");
	}
	appContext().pickerBreadcrumb("merge-message-done"); // diag45
	}
	catch(std::exception &err)
	{
		appContext().pickerBreadcrumb("merge-exception"); // diag41
		log.error("mergeIntoLibrary failed:{}", err.what());
		app().postErrorMessage(std::format("Couldn't add to library: {}", err.what()));
	}
	catch(...)
	{
		appContext().pickerBreadcrumb("merge-exception"); // diag41
		log.error("mergeIntoLibrary failed with unknown exception");
		app().postErrorMessage("Couldn't add to library");
	}
}

void RecentContentView::openSearch(const Input::Event &e)
{
	pushAndShowNewCollectTextInputView(attachParams(), e,
		"Search Library", searchQuery.c_str(),
		[this](CollectTextInputView &view, const char *str)
		{
			if(str)
				setSearchQuery(str);
			view.dismiss();
			return false;
		});
}

void RecentContentView::setSearchQuery(std::string query)
{
	searchQuery = std::move(query);
	searchQuery16 = toUTF16String(searchQuery);
	rebuildDisplay();
	selected = selNone;
	setScrollOffset(0);
	place();
	prepareDraw();
	postDraw();
}

void RecentContentView::activate(int idx, const Input::Event &e)
{
	if(isChipSel(idx))
	{
		selectChip(chipSelIndex(idx), e);
		return;
	}
	switch(idx)
	{
		case selCustomize: openCustomize(e); break;
		case selPlus: openAddMenu(e); break;
		case selSearch: openSearch(e); break;
		case selFavorites:
			favoritesOnly = !favoritesOnly;
			rebuildDisplay();
			selected = selNone;
			setScrollOffset(0);
			place();
			prepareDraw();
			postDraw();
			break;
		case selClearSearch: setSearchQuery(""); break;
		case selScanFolder: scanFolder(e); break;
		case selAddFiles: addFiles(e); break;
		default:
			if(idx >= 0 && idx < displayCount())
				launchCell(idx, e);
			break;
	}
}

bool RecentContentView::inputEvent(const Input::Event &e, ViewInputEventParams)
{
	auto motionEv = e.motionEvent();
	// collection chip row: tap selects, horizontal drag scrolls
	// the row itself, long-press renames/deletes. Handled before
	// the vertical scroll tracker so a sideways drag on the row
	// never scrolls the grid.
	if(isLibrary() && motionEv && motionEv->isPointer() &&
		(motionEv->key() & Input::Pointer::LBUTTON))
	{
		if(motionEv->pushed())
		{
			if(int chip = chipAtPoint(motionEv->pos()); chip >= 0)
			{
				hasFocus = true;
				chipPressed = chip;
				chipDragStartX = motionEv->pos().x;
				chipDragStartScroll = chipScrollX;
				chipDragged = false;
				chipLongPressFired = false;
				chipLongPressIdx = chip;
				chipLongPressEvent = e;
				cancelLongPress();
				pressed = selNone;
				selected = selChipBase - chip;
				if(chips[chip].kind == Chip::Kind::Collection)
					chipLongPressTimer.runIn(Milliseconds{500});
				postDraw();
				return true;
			}
		}
		else if(chipPressed >= 0)
		{
			if(motionEv->isOff())
			{
				chipLongPressTimer.cancel();
				int chip = chipPressed;
				bool wasLongPress = chipLongPressFired;
				bool wasDragged = chipDragged;
				chipPressed = selNone;
				chipLongPressFired = false;
				chipDragged = false;
				selected = selNone;
				postDraw();
				if(!wasLongPress && !wasDragged &&
					!motionEv->canceled() &&
					chipAtPoint(motionEv->pos()) == chip)
					selectChip(chip, e);
				return true;
			}
			if(motionEv->moved())
			{
				int dx = motionEv->pos().x - chipDragStartX;
				if(std::abs(dx) > gap)
				{
					chipDragged = true;
					chipLongPressTimer.cancel();
				}
				if(chipDragged)
				{
					chipScrollX = std::clamp(
						chipDragStartScroll - dx, 0,
						chipScrollMax);
					postDraw();
				}
				return true;
			}
			return true;
		}
	}
	if(motionEv && scrollInputEvent(*motionEv))
	{
		// a scroll drag wins over the long-press: the drag
		// tracker only reports dragging past its movement
		// threshold, so a still hold never reaches this branch
		cancelLongPress();
		selected = selNone;
		pressed = selNone;
		prepareDraw();
		return true;
	}
	if(motionEv && motionEv->isPointer() &&
		(motionEv->key() & Input::Pointer::LBUTTON))
	{
		if(!pointIsInView(motionEv->pos()))
		{
			if(motionEv->isOff() || motionEv->moved())
				cancelLongPress();
			return false;
		}
		int idx = cellAtPoint(motionEv->pos());
		if(motionEv->pushed())
		{
			hasFocus = true;
			pressed = idx;
			selected = idx;
			longPressFired = false;
			if(idx >= 0)
				startLongPress(idx, e);
			else
				cancelLongPress();
			postDraw();
			return true;
		}
		if(motionEv->isOff())
		{
			cancelLongPress();
			int wasPressed = pressed;
			bool wasLongPress = longPressFired;
			longPressFired = false;
			pressed = selNone;
			selected = selNone;
			postDraw();
			if(!wasLongPress && !motionEv->canceled() &&
				idx != selNone && idx == wasPressed)
				activate(idx, e);
			return true;
		}
		// moved below the scroll threshold: sliding off the
		// pressed cell cancels the long-press
		if(longPressIdx >= 0 && idx != longPressIdx)
			cancelLongPress();
		return true;
	}
	auto keyEv = e.keyEvent();
	if(!keyEv)
		return false;
	// gamepad/keyboard input takes over from any pending press
	cancelLongPress();
	int count = displayCount();
	// header icons left-to-right
	std::vector<int> header{selCustomize};
	if(isLibrary())
		header = {selFavorites, selSearch, selPlus, selCustomize};
	auto headerPos = [&](int sel)
	{
		for(int i = 0; i < int(header.size()); i++)
			if(header[i] == sel)
				return i;
		return -1;
	};
	auto moveTo = [&](int idx)
	{
		selected = idx;
		if(isChipSel(idx))
		{
			int chip = chipSelIndex(idx);
			if(chip >= 0 && chip < int(chips.size()) &&
				chips[chip].kind != Chip::Kind::Plus)
			{
				auto rect = viewRect();
				int left = chips[chip].x;
				int right = left + chips[chip].w;
				if(left - chipScrollX < gap)
					chipScrollX = std::max(0, left - gap);
				else if(right - chipScrollX > rect.xSize() - gap)
					chipScrollX = right - rect.xSize() + gap;
			}
		}
		scrollToSelected();
		prepareDraw();
		postDraw();
		return true;
	};
	if(keyEv->pushed(Input::DefaultKey::CONFIRM))
	{
		if(selected != selNone)
			activate(selected, e);
		return true;
	}
	if(keyEv->pushed(Input::DefaultKey::LEFT))
	{
		if(isChipSel(selected) && chipSelIndex(selected) > 0)
			return moveTo(selected + 1);
		if(int pos = headerPos(selected); pos > 0)
			return moveTo(header[pos - 1]);
		if(selected == selClearSearch)
			return moveTo(selSearch);
		if(selected > 0 && selected < count && selected % columns != 0)
			return moveTo(selected - 1);
		return true;
	}
	if(keyEv->pushed(Input::DefaultKey::RIGHT))
	{
		if(isChipSel(selected) &&
			chipSelIndex(selected) + 1 < int(chips.size()))
			return moveTo(selected - 1);
		if(int pos = headerPos(selected);
			pos >= 0 && pos + 1 < int(header.size()))
			return moveTo(header[pos + 1]);
		if(selected >= 0 && selected < count - 1 &&
			selected % columns != columns - 1)
			return moveTo(selected + 1);
		return true;
	}
	if(keyEv->pushed(Input::DefaultKey::UP))
	{
		if(headerPos(selected) >= 0)
		{
			if(moveFocusToNextView(e, CT2DO))
				selected = selNone;
			return true;
		}
		if(selected == selAddFiles)
			return moveTo(selScanFolder);
		if(selected == selScanFolder)
			return moveTo(selCustomize);
		if(isChipSel(selected))
			return moveTo(selCustomize);
		if(selected == selClearSearch)
			return moveTo(chipRowH ? selChipBase : selCustomize);
		if(selected >= 0 && selected < columns)
			return moveTo(!searchQuery.empty() ? selClearSearch :
				chipRowH ? selChipBase : selCustomize);
		if(selected >= columns)
			return moveTo(selected - columns);
		if(selected == selNone && count)
			return moveTo(count - 1);
		return true;
	}
	if(keyEv->pushed(Input::DefaultKey::DOWN))
	{
		if(headerPos(selected) >= 0 && chipRowH)
			return moveTo(selChipBase);
		if(isChipSel(selected) || headerPos(selected) >= 0 ||
			selected == selClearSearch)
		{
			if(isLibrary() && entries.empty())
				return moveTo(selScanFolder);
			return moveTo(count ? std::min(columns - 1, count - 1) : selCustomize);
		}
		if(selected == selScanFolder)
			return moveTo(selAddFiles);
		if(selected >= 0 && selected < count)
		{
			int below = selected + columns;
			if(below < count)
				return moveTo(below);
			int lastRowStart = (count - 1) / columns * columns;
			if(selected < lastRowStart)
				return moveTo(count - 1);
			return true; // last row: stay (Clear lives in customize)
		}
		if(selected == selNone)
			return moveTo(count ? 0 : selCustomize);
		return true;
	}
	return false;
}

}
