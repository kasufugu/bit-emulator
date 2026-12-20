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

#include <emuframework/StateThumbnail.hh>
import imagine;

namespace EmuEx
{

using namespace IG;

constexpr SystemLogger log{"StateThumbnail"};
constexpr int maxThumbWidth = 256;

struct ThumbnailHeader
{
	char magic[4]{'B', 'T', 'H', '1'};
	uint16_t w{};
	uint16_t h{};
	uint8_t format{}; // 0 = RGB565
	uint8_t reserved[7]{};
};
static_assert(sizeof(ThumbnailHeader) == 16);

FS::PathString stateThumbnailPath(CStringView statePath)
{
	FS::PathString path{statePath};
	path += ".thumb";
	return path;
}

FS::PathString contentThumbnailDirectory(ApplicationContext ctx,
	std::string_view shortSystemName, bool createDirectory)
{
	if(shortSystemName.empty())
		return {};
	try
	{
		return createDirectory ?
			FS::createDirectorySegments(ctx.storagePath(), "EmuEx",
				shortSystemName, "thumbnails") :
			FS::pathString(ctx.storagePath(), "EmuEx",
				shortSystemName, "thumbnails");
	}
	catch(std::exception &err)
	{
		log.error("error making thumbnail dir:{}", err.what());
		return {};
	}
}

FS::PathString contentThumbnailPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory)
{
	if(contentName.empty())
		return {};
	auto dir = contentThumbnailDirectory(ctx, shortSystemName,
		createDirectory);
	if(dir.empty())
		return {};
	FS::FileString filename{contentName};
	filename += ".thumb";
	return FS::pathString(dir, filename);
}

FS::PathString legacyContentThumbnailPath(CStringView contentPath)
{
	// diag41: a "<uri>.thumb" string-concatenated URI is not a valid
	// document URI and only makes the provider chase a nonexistent
	// document; legacy thumbnails only exist next to plain paths
	if(contentPath.empty() || std::string_view{contentPath}.contains("://"))
		return {};
	FS::PathString path{contentPath};
	path += ".thumb";
	return path;
}

bool writeStateThumbnail(ApplicationContext ctx, PixmapView pix, CStringView path,
	float displayAspectRatio)
{
	if(!pix || pix.w() <= 0 || pix.h() <= 0)
		return false;
	try
	{
		int dstW = std::min(pix.w(), maxThumbWidth);
		int dstH;
		if(displayAspectRatio > 0.f && std::isfinite(displayAspectRatio))
		{
			// Resample to the on-screen aspect: hi-res modes (e.g. Saturn
			// 704x224) would otherwise be stored/displayed stretched wide,
			// and interlaced weave frames (e.g. 320x448) stretched tall.
			dstH = int(std::lround(dstW / displayAspectRatio));
			if(dstH > maxThumbWidth)
			{
				dstH = maxThumbWidth;
				dstW = int(std::lround(dstH * displayAspectRatio));
			}
			dstW = std::clamp(dstW, 1, maxThumbWidth);
			dstH = std::clamp(dstH, 1, maxThumbWidth);
		}
		else
		{
			dstH = std::max(1, pix.h() * dstW / pix.w());
		}
		MemPixmap dst{{{dstW, dstH}, PixelFmtRGB565}};
		if(dstW == pix.w() && dstH == pix.h())
		{
			dst.view().writeConverted(pix);
		}
		else
		{
			// nearest-neighbor sample into a same-format temp, then convert;
			// runs once per save so clarity beats cleverness here
			MemPixmap sampled{{{dstW, dstH}, pix.format()}};
			auto sampledView = sampled.view();
			int bpp = pix.format().bytesPerPixel();
			for(int y = 0; y < dstH; y++)
			{
				int srcY = y * pix.h() / dstH;
				for(int x = 0; x < dstW; x++)
				{
					int srcX = x * pix.w() / dstW;
					std::memcpy(sampledView.data({x, y}), pix.data({srcX, srcY}), bpp);
				}
			}
			dst.view().writeConverted(sampledView);
		}
		std::span<const uint8_t> raw{reinterpret_cast<const uint8_t*>(dst.view().data()),
			size_t(dstW) * dstH * 2};
		DynArray<uint8_t> compressed = dynArrayForOverwrite<uint8_t>(raw.size() + raw.size() / 2 + 128);
		size_t compressedSize = compressGzip(compressed, raw, 1);
		if(!compressedSize)
			return false;
		ThumbnailHeader header{.w = uint16_t(dstW), .h = uint16_t(dstH)};
		auto file = ctx.openFileUri(path, OpenFlags::newFile());
		file.write(std::span<const uint8_t>{reinterpret_cast<const uint8_t*>(&header), sizeof(header)});
		file.write(std::span<const uint8_t>{compressed.data(), compressedSize});
		log.info("wrote thumbnail:{} ({}x{}, {} bytes)", path, dstW, dstH,
			sizeof(header) + compressedSize);
		return true;
	}
	catch(std::exception &err)
	{
		log.error("error writing thumbnail:{}:{}", path, err.what());
		return false;
	}
}

Gfx::Texture loadStateThumbnail(Gfx::Renderer &r, ApplicationContext ctx, CStringView path)
{
	try
	{
		if(!ctx.fileUriExists(path))
			return {};
		auto file = ctx.openFileUri(path, {.accessHint = IOAccessHint::All});
		auto buff = file.buffer(IOBufferMode::Release);
		std::span<uint8_t> data = buff;
		if(data.size() <= sizeof(ThumbnailHeader))
			return {};
		ThumbnailHeader header;
		std::memcpy(&header, data.data(), sizeof(header));
		if(std::memcmp(header.magic, "BTH1", 4) != 0 || header.format != 0 ||
			header.w == 0 || header.h == 0 || header.w > maxThumbWidth || header.h > maxThumbWidth)
		{
			log.error("invalid thumbnail:{}", path);
			return {};
		}
		MemPixmap pix{{{header.w, header.h}, PixelFmtRGB565}};
		std::span<uint8_t> raw{reinterpret_cast<uint8_t*>(pix.view().data()),
			size_t(header.w) * header.h * 2};
		size_t uncompressedSize = uncompressGzip(raw, data.subspan(sizeof(ThumbnailHeader)));
		if(uncompressedSize != raw.size())
		{
			log.error("error decompressing thumbnail:{}", path);
			return {};
		}
		return r.makeTexture(Data::PixmapSource{pix.view()}, Gfx::SamplerConfigs::noMipClamp, false);
	}
	catch(std::exception &err)
	{
		log.error("error loading thumbnail:{}:{}", path, err.what());
		return {};
	}
}

Gfx::Texture loadContentThumbnail(Gfx::Renderer &r, ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	CStringView legacyContentPath)
{
	auto path = contentThumbnailPath(ctx, shortSystemName, contentName);
	if(path.size())
	{
		if(auto tex = loadStateThumbnail(r, ctx, path))
			return tex;
	}
	auto legacyPath = legacyContentThumbnailPath(legacyContentPath);
	if(legacyPath.empty() || legacyPath == path)
		return {};
	auto tex = loadStateThumbnail(r, ctx, legacyPath);
	if(!tex)
		return {};
	// Adopt the legacy ROM-adjacent thumbnail into the app folder,
	// keeping the source copy as a leftover (never deleted). A
	// failure here only means the fallback runs again next time.
	try
	{
		auto destPath = contentThumbnailPath(ctx, shortSystemName,
			contentName, true);
		if(destPath.size())
		{
			auto src = ctx.openFileUri(legacyPath,
				{.accessHint = IOAccessHint::All});
			auto buff = src.buffer(IOBufferMode::Release);
			auto dest = ctx.openFileUri(destPath, OpenFlags::newFile());
			dest.write(buff.span());
			log.info("adopted content thumbnail:{} -> {}", legacyPath, destPath);
		}
	}
	catch(std::exception &err)
	{
		log.error("error adopting content thumbnail:{}:{}", legacyPath, err.what());
	}
	return tex;
}

namespace
{

FS::PathString contentSidecarPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	std::string_view ext, bool createDirectory)
{
	if(contentName.empty())
		return {};
	auto dir = contentThumbnailDirectory(ctx, shortSystemName,
		createDirectory);
	if(dir.empty())
		return {};
	FS::FileString filename{contentName};
	filename += ext;
	return FS::pathString(dir, filename);
}

void parseContentMeta(std::string_view text, ContentMeta &meta)
{
	while(text.size())
	{
		auto lineEnd = text.find('\n');
		auto line = text.substr(0, lineEnd);
		text = lineEnd == std::string_view::npos ?
			std::string_view{} : text.substr(lineEnd + 1);
		if(!line.empty() && line.back() == '\r')
			line.remove_suffix(1);
		auto eq = line.find('=');
		if(eq == std::string_view::npos)
			continue;
		auto key = line.substr(0, eq);
		auto value = line.substr(eq + 1);
		if(key == "fav")
			meta.favorite = value == "1";
		else if(key == "name")
			meta.displayName = value;
		else if(key == "cover")
			meta.coverFill = value == "fill";
		else if(key == "col" && value.size() &&
			std::find(meta.collections.begin(),
				meta.collections.end(), value) ==
				meta.collections.end())
			meta.collections.emplace_back(value);
	}
}

} // namespace

FS::PathString contentMetaPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory)
{
	return contentSidecarPath(ctx, shortSystemName, contentName,
		".meta", createDirectory);
}

FS::PathString contentCoverPath(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	bool createDirectory)
{
	return contentSidecarPath(ctx, shortSystemName, contentName,
		".cover", createDirectory);
}

std::map<std::string, ContentMeta> loadAllContentMeta(
	ApplicationContext ctx, std::string_view shortSystemName)
{
	std::map<std::string, ContentMeta> result;
	auto dir = contentThumbnailDirectory(ctx, shortSystemName);
	if(dir.empty())
		return result;
	struct State
	{
		ApplicationContext ctx;
		std::map<std::string, ContentMeta> *result;
	} state{ctx, &result};
	try
	{
		ctx.forEachInDirectoryUri(dir.c_str(),
			[state = &state](const FS::directory_entry &entry)
			{
				if(entry.type() != FS::file_type::regular)
					return true;
				std::string_view name{entry.name()};
				bool isMeta = name.ends_with(".meta");
				bool isCover = name.ends_with(".cover");
				if(!isMeta && !isCover)
					return true;
				auto gameName = std::string{
					name.substr(0, name.size() - (isMeta ? 5 : 6))};
				// "collections.meta" holds the collection
				// definitions, not a game's metadata
				if(gameName.empty() ||
					(isMeta && (gameName == "collections" || gameName == "library")))
					return true;
				auto &meta = (*state->result)[gameName];
				if(isCover)
				{
					meta.hasCover = true;
					return true;
				}
				try
				{
					auto file = state->ctx.openFileUri(entry.path(),
						{.accessHint = IOAccessHint::All});
					auto buff = file.buffer(IOBufferMode::Release);
					std::span<uint8_t> data = buff;
					parseContentMeta(
						{reinterpret_cast<const char*>(data.data()),
							data.size()}, meta);
				}
				catch(std::exception &err)
				{
					log.error("error reading meta:{}:{}", entry.path(),
						err.what());
				}
				return true;
			}, {.test = true});
	}
	catch(std::exception &err)
	{
		// folder may not exist yet (nothing played/customized)
		log.info("no content meta folder:{}:{}", dir, err.what());
	}
	return result;
}

bool saveContentMeta(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	const ContentMeta &meta)
{
	try
	{
		if(meta.empty())
		{
			// nothing left to remember: drop the sidecar so the
			// folder only holds real customizations
			auto path = contentMetaPath(ctx, shortSystemName, contentName);
			if(path.size() && ctx.fileUriExists(path))
				ctx.removeFileUri(path);
			return true;
		}
		auto path = contentMetaPath(ctx, shortSystemName, contentName, true);
		if(path.empty())
			return false;
		std::string text;
		if(meta.favorite)
			text += "fav=1\n";
		if(meta.displayName.size())
		{
			// one line, key=value: strip line breaks from the name
			std::string name;
			for(char c : meta.displayName)
				if(c != '\n' && c != '\r')
					name += c;
			text += "name=" + name + "\n";
		}
		if(meta.hasCover)
			text += meta.coverFill ? "cover=fill\n" : "cover=fit\n";
		for(auto &col : meta.collections)
		{
			std::string name;
			for(char c : col)
				if(c != '\n' && c != '\r')
					name += c;
			if(name.size())
				text += "col=" + name + "\n";
		}
		auto file = ctx.openFileUri(path, OpenFlags::newFile());
		file.write(std::span<const uint8_t>{
			reinterpret_cast<const uint8_t*>(text.data()), text.size()});
		log.info("wrote content meta:{} (fav:{} name:{} cover:{})",
			path, meta.favorite, meta.displayName, meta.hasCover);
		return true;
	}
	catch(std::exception &err)
	{
		log.error("error writing content meta:{}:{}", contentName, err.what());
		return false;
	}
}

std::vector<std::string> loadCollectionDefinitions(
	ApplicationContext ctx, std::string_view shortSystemName)
{
	std::vector<std::string> names;
	try
	{
		auto path = contentMetaPath(ctx, shortSystemName, "collections");
		if(path.empty() || !ctx.fileUriExists(path))
			return names;
		auto file = ctx.openFileUri(path,
			{.accessHint = IOAccessHint::All});
		auto buff = file.buffer(IOBufferMode::Release);
		std::span<uint8_t> data = buff;
		ContentMeta meta;
		parseContentMeta(
			{reinterpret_cast<const char*>(data.data()), data.size()},
			meta);
		names = std::move(meta.collections);
	}
	catch(std::exception &err)
	{
		log.error("error reading collection definitions:{}", err.what());
	}
	return names;
}

bool saveCollectionDefinitions(ApplicationContext ctx,
	std::string_view shortSystemName,
	const std::vector<std::string> &names)
{
	try
	{
		if(names.empty())
		{
			auto path = contentMetaPath(ctx, shortSystemName,
				"collections");
			if(path.size() && ctx.fileUriExists(path))
				ctx.removeFileUri(path);
			return true;
		}
		auto path = contentMetaPath(ctx, shortSystemName,
			"collections", true);
		if(path.empty())
			return false;
		std::string text;
		for(auto &col : names)
		{
			std::string name;
			for(char c : col)
				if(c != '\n' && c != '\r')
					name += c;
			if(name.size())
				text += "col=" + name + "\n";
		}
		auto file = ctx.openFileUri(path, OpenFlags::newFile());
		file.write(std::span<const uint8_t>{
			reinterpret_cast<const uint8_t*>(text.data()), text.size()});
		log.info("wrote collection definitions:{} ({} collections)",
			path, names.size());
		return true;
	}
	catch(std::exception &err)
	{
		log.error("error writing collection definitions:{}", err.what());
		return false;
	}
}

void removeLibraryListMirror(ApplicationContext ctx,
	std::string_view shortSystemName)
{
	try
	{
		auto path = contentMetaPath(ctx, shortSystemName, "library");
		if(path.size() && ctx.fileUriExists(path))
		{
			ctx.removeFileUri(path);
			log.info("removed legacy library list mirror:{}", path);
		}
	}
	catch(std::exception &err)
	{
		log.error("error removing library list mirror:{}", err.what());
	}
}

bool writeContentCover(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName,
	PixmapView pix)
{
	if(!pix || pix.w() <= 0 || pix.h() <= 0)
		return false;
	auto path = contentCoverPath(ctx, shortSystemName, contentName, true);
	if(path.empty())
		return false;
	// passing the image aspect caps both sides at the thumbnail
	// limit, so portrait box art is stored whole (Fit) and the
	// Fill crop happens at draw time
	return writeStateThumbnail(ctx, pix, path,
		float(pix.w()) / float(pix.h()));
}

Gfx::Texture loadContentCover(Gfx::Renderer &r, ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName)
{
	auto path = contentCoverPath(ctx, shortSystemName, contentName);
	if(path.empty())
		return {};
	return loadStateThumbnail(r, ctx, path);
}

bool removeContentCover(ApplicationContext ctx,
	std::string_view shortSystemName, std::string_view contentName)
{
	try
	{
		auto path = contentCoverPath(ctx, shortSystemName, contentName);
		return path.empty() || !ctx.fileUriExists(path) ||
			ctx.removeFileUri(path);
	}
	catch(std::exception &err)
	{
		log.error("error removing cover:{}:{}", contentName, err.what());
		return false;
	}
}

}
