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

FS::PathString contentThumbnailPath(CStringView contentPath)
{
	if(contentPath.empty())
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

}
