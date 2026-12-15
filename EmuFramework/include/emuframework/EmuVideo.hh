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
#include <emuframework/EmuSystemTask.hh>
#include <emuframework/EmuSystemTaskContext.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/gfx/PixmapBufferTexture.hh>
#endif

namespace EmuEx
{

using namespace IG;
class EmuVideo;
class EmuSystem;

class [[nodiscard]] EmuVideoImage
{
public:
	constexpr EmuVideoImage() = default;
	EmuVideoImage(EmuSystemTaskContext, EmuVideo&, Gfx::LockedTextureBuffer);
	MutablePixmapView pixmap() const;
	explicit operator bool() const;
	void endFrame();

protected:
	EmuSystemTaskContext taskCtx;
	EmuVideo* emuVideo{};
	Gfx::LockedTextureBuffer texBuff;
};

class EmuVideo : public EmuAppHelper
{
public:
	constexpr EmuVideo() = default;
	void setRendererTask(Gfx::RendererTask&);
	bool hasRendererTask() const;
	bool setFormat(PixmapDesc, EmuSystemTaskContext _ = {});
	void resetImage(PixelFormat newFmt = {});
	PixmapDesc deleteImage();
	EmuVideoImage startFrame(EmuSystemTaskContext);
	void startFrame(EmuSystemTaskContext, PixmapView);
	EmuVideoImage startFrameWithFormat(EmuSystemTaskContext, PixmapDesc);
	void startFrameWithFormat(EmuSystemTaskContext, PixmapView);
	void startFrameWithAltFormat(EmuSystemTaskContext, PixmapView);
	void startUnchangedFrame(EmuSystemTaskContext);
	void finishFrame(EmuSystemTaskContext, Gfx::LockedTextureBuffer);
	void finishFrame(EmuSystemTaskContext, PixmapView);
	void clear();
	void takeGameScreenshot();
	// Capture the next finished frame as a save-state thumbnail sidecar.
	// Shares the screenshotNextFrame branch so the per-frame cost is unchanged.
	void captureStateThumbnail(FS::PathString path);
	// Same, for the game-list thumbnail next to the ROM file. Kept separate
	// from the state thumbnail path so a pending capture of one kind never
	// overwrites the other.
	void captureContentThumbnail(FS::PathString path);
	// Drop a pending content thumbnail capture that didn't produce a frame
	// (e.g. the system can't re-render its framebuffer on demand), so it
	// can't land on a later frame of different content.
	void cancelPendingContentThumbnail();
	bool isExternalTexture() const;
	Gfx::PixmapBufferTexture& image();
	// Opt-in for HW-rendering cores (e.g. BitN64): display an
	// externally-owned GL texture (the core's render target) instead
	// of the pixmap buffer. The pixmap buffer still defines the
	// video size/format via setFormat. Pass an empty span to revert
	// to the pixmap buffer. Other apps never set this.
	void setExternalImage(Gfx::TextureSpan span) { externalImage = span; }
	bool hasExternalImage() const { return bool(externalImage); }
	Gfx::TextureSpan imageSpan() const
	{
		return externalImage ? externalImage : static_cast<Gfx::TextureSpan>(vidImg);
	}
	// HW-rendering counterpart of the screenshot branch in
	// finishFrame: if a screenshot/thumbnail capture is pending,
	// consume it with the supplied readback pixmap. Returns true
	// when a capture was pending.
	bool captureExternalFrame(EmuSystemTaskContext, PixmapView);
	// HW-rendering systems check this before readback so the
	// glReadPixels cost is only paid on capture frames
	bool hasPendingCapture() const { return screenshotNextFrame; }
	Gfx::Renderer& renderer() const;
	ApplicationContext appContext() const;
	WSize size() const;
	bool formatIsEqual(PixmapDesc desc) const;
	void setTextureBufferMode(EmuSystem&, Gfx::TextureBufferMode);
	void setSampler(Gfx::TextureSamplerConfig);
	constexpr auto colorSpace() const { return colSpace; }
	bool setRenderPixelFormat(EmuSystem&, PixelFormat, Gfx::ColorSpace);
	PixelFormat renderPixelFormat() const;
	PixelFormat internalRenderPixelFormat() const;
	static Gfx::TextureSamplerConfig samplerConfigForLinearFilter(bool useLinearFilter);
	static MutablePixmapView takeInterlacedFields(MutablePixmapView, bool isOddField);

protected:
	Gfx::RendererTask* rTask{};
	Gfx::PixmapBufferTexture vidImg;
	Gfx::TextureSpan externalImage{}; // HW-rendering opt-in, see setExternalImage
	PixelFormat renderFmt;
	Gfx::TextureBufferMode bufferMode{};
	bool screenshotNextFrame{};
	bool screenshotWanted{};
	FS::PathString thumbnailPath{};
	FS::PathString contentThumbnailPath{};
	Gfx::ColorSpace colSpace{Gfx::ColorSpace::LINEAR};
	bool useLinearFilter{true};

	void doScreenshot(EmuSystemTaskContext, PixmapView);
	void postFrameFinished(EmuSystemTaskContext);
	Gfx::TextureSamplerConfig samplerConfig() const { return samplerConfigForLinearFilter(useLinearFilter); }

public:
	bool isOddField{};
};

}
