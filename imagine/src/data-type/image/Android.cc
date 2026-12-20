/*  This file is part of Imagine.

	Imagine is free software: you can redistribute it and/or modify
	it under the terms of the GNU General Public License as published by
	the Free Software Foundation, either version 3 of the License, or
	(at your option) any later version.

	Imagine is distributed in the hope that it will be useful,
	but WITHOUT ANY WARRANTY; without even the implied warranty of
	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
	GNU General Public License for more details.

	You should have received a copy of the GNU General Public License
	along with Imagine.  If not, see <http://www.gnu.org/licenses/> */

#include <imagine/data-type/image/PixmapReader.hh>
#include <imagine/data-type/image/PixmapWriter.hh>
#include <imagine/data-type/image/PixmapSource.hh>
#include <imagine/base/Application.hh>
#include <imagine/logger/SystemLogger.hh>
#include <imagine/io/IO.hh>
#include <android/bitmap.h>
#include <algorithm>
#include <array>
#include <vector>
import imagine.internal.android;

namespace IG::Data
{

static SystemLogger log{"BitmapData"};

BitmapFactoryReader::BitmapFactoryReader(ApplicationContext ctx):
	appPtr{&ctx.application()},
	baseActivity{ctx.baseActivityObject()},
	jRecycleBitmap{ctx.application().recycleBitmapMethod()}
{
	auto env = ctx.mainThreadJniEnv();
	jBitmapFactory = {env, env->FindClass("android/graphics/BitmapFactory")};
	jDecodeFile = {env, (jclass)jBitmapFactory, "decodeFile", "(Ljava/lang/String;)Landroid/graphics/Bitmap;"};
	jDecodeAsset = {env, baseActivity, "bitmapDecodeAsset", "(Ljava/lang/String;)Landroid/graphics/Bitmap;"};
	jDecodeUri = {env, baseActivity, "bitmapDecodeUri", "(Ljava/lang/String;)Landroid/graphics/Bitmap;"};
}

static PixmapImage makePixmapImage(JNIEnv *env, jobject bitmap, JNI::InstMethod<void()> recycle)
{
	void *buff;
	AndroidBitmap_lockPixels(env, bitmap, &buff);
	auto pix = makePixmapView(env, bitmap, buff, {});
	return PixmapImage{{env, bitmap, recycle}, pix};
}

PixmapImage PixmapReader::load(const char *name, PixmapReaderParams) const
{
	auto env = app().thisThreadJniEnv();
	auto nameJStr = env->NewStringUTF(name);
	auto bitmap = jDecodeFile(env, (jclass)jBitmapFactory, nameJStr);
	env->DeleteLocalRef(nameJStr);
	if(!bitmap)
	{
		log.error("couldn't decode file:{}", name);
		return {};
	}
	return makePixmapImage(env, bitmap, jRecycleBitmap);
}


PixmapImage PixmapReader::loadUri(const char *uri, PixmapReaderParams) const
{
	auto env = app().thisThreadJniEnv();
	auto uriJStr = env->NewStringUTF(uri);
	auto bitmap = jDecodeUri(env, baseActivity, uriJStr);
	env->DeleteLocalRef(uriJStr);
	if(env->ExceptionCheck())
	{
		env->ExceptionClear();
		bitmap = nullptr;
	}
	if(!bitmap)
	{
		log.error("couldn't decode URI:{}", uri);
		return {};
	}
	return makePixmapImage(env, bitmap, jRecycleBitmap);
}

// Decode an image held in memory (e.g. picked through the Storage
// Access Framework, where no plain file path exists). Large images
// are down-sampled during decode so a full-size photo never lands
// in memory just to become a small cover/thumbnail.
PixmapImage PixmapReader::load(IO io, PixmapReaderParams) const
{
	auto env = app().thisThreadJniEnv();
	// Read sequentially to EOF instead of trusting size()/mmap:
	// SAF providers may hand out pipes or fds whose fstat size is
	// 0 or not mmap-able, and a single pread may return short.
	std::vector<uint8_t> storage;
	if(auto ioSize = io.size(); ioSize && ioSize <= 64 * 1024 * 1024)
		storage.reserve(ioSize);
	std::array<uint8_t, 65536> chunk;
	for(;;)
	{
		auto bytesRead = io.read(chunk.data(), chunk.size());
		if(bytesRead < 0)
			return {};
		if(bytesRead == 0)
			break;
		storage.insert(storage.end(), chunk.data(), chunk.data() + bytesRead);
		if(storage.size() > 64 * 1024 * 1024)
			return {};
	}
	std::span<uint8_t> data = storage;
	if(data.empty())
		return {};
	auto byteArray = env->NewByteArray(jsize(data.size()));
	if(!byteArray)
		return {};
	env->SetByteArrayRegion(byteArray, 0, jsize(data.size()),
		reinterpret_cast<const jbyte*>(data.data()));
	auto optionsClass = env->FindClass("android/graphics/BitmapFactory$Options");
	auto optionsCtor = env->GetMethodID(optionsClass, "<init>", "()V");
	auto options = env->NewObject(optionsClass, optionsCtor);
	auto decodeByteArray = env->GetStaticMethodID((jclass)jBitmapFactory,
		"decodeByteArray",
		"([BIILandroid/graphics/BitmapFactory$Options;)Landroid/graphics/Bitmap;");
	// first pass: bounds only, to pick a sample size that keeps the
	// longer side at most 1024px
	env->SetBooleanField(options,
		env->GetFieldID(optionsClass, "inJustDecodeBounds", "Z"), JNI_TRUE);
	env->CallStaticObjectMethod((jclass)jBitmapFactory, decodeByteArray,
		byteArray, 0, jsize(data.size()), options);
	if(env->ExceptionCheck())
		env->ExceptionClear();
	int outW = env->GetIntField(options,
		env->GetFieldID(optionsClass, "outWidth", "I"));
	int outH = env->GetIntField(options,
		env->GetFieldID(optionsClass, "outHeight", "I"));
	if(outW <= 0 || outH <= 0)
	{
		log.error("couldn't decode image data ({} bytes)", data.size());
		env->DeleteLocalRef(byteArray);
		env->DeleteLocalRef(options);
		return {};
	}
	// Sample by the longer side: requiring both sides to stay
	// >=512 left tall/wide images (portrait screenshots, long
	// captures) at full size, which can OOM on low-end devices.
	int sample = 1;
	while(std::max(outW, outH) / (sample * 2) >= 512)
		sample *= 2;
	env->SetBooleanField(options,
		env->GetFieldID(optionsClass, "inJustDecodeBounds", "Z"), JNI_FALSE);
	env->SetIntField(options,
		env->GetFieldID(optionsClass, "inSampleSize", "I"), sample);
	auto bitmap = env->CallStaticObjectMethod((jclass)jBitmapFactory,
		decodeByteArray, byteArray, 0, jsize(data.size()), options);
	if(env->ExceptionCheck())
	{
		env->ExceptionClear();
		bitmap = nullptr;
	}
	env->DeleteLocalRef(byteArray);
	env->DeleteLocalRef(options);
	if(!bitmap)
	{
		log.error("couldn't decode image data ({} bytes)", data.size());
		return {};
	}
	return makePixmapImage(env, bitmap, jRecycleBitmap);
}

PixmapImage PixmapReader::loadAsset(const char *name, PixmapReaderParams, const char *) const
{
	log.info("loading asset:{}", name);
	auto env = app().thisThreadJniEnv();
	auto nameJStr = env->NewStringUTF(name);
	auto bitmap = jDecodeAsset(env, baseActivity, nameJStr);
	env->DeleteLocalRef(nameJStr);
	if(!bitmap)
	{
		log.error("couldn't decode asset:{}", name);
		return {};
	}
	return makePixmapImage(env, bitmap, jRecycleBitmap);
}

BitmapFactoryImage::BitmapFactoryImage(JNI::LockedLocalBitmap lockedBitmap, PixmapView pix):
	lockedBitmap{std::move(lockedBitmap)}, pixmap_{pix} {}

PixmapImage::operator bool() const
{
	return (bool)lockedBitmap;
}

void PixmapImage::write(MutablePixmapView dest)
{
	dest.write(pixmap_, {});
}

PixmapView PixmapImage::pixmapView()
{
	return pixmap_;
}

PixmapImage::operator PixmapSource()
{
	return {pixmapView()};
}

bool PixmapImage::isPremultipled() const { return true; }

BitmapWriter::BitmapWriter(ApplicationContext ctx):
	appPtr{&ctx.application()},
	baseActivity{ctx.baseActivityObject()}
{
	auto env = ctx.mainThreadJniEnv();
	auto baseActivityCls = env->GetObjectClass(baseActivity);
	jMakeBitmap = {env, baseActivityCls, "makeBitmap", "(III)Landroid/graphics/Bitmap;"};
	jWritePNG = {env, baseActivityCls, "writePNG", "(Landroid/graphics/Bitmap;Ljava/lang/String;)Z"};
}

bool PixmapWriter::writeToFile(PixmapView pix, const char *path) const
{
	auto env = app().thisThreadJniEnv();
	auto aFormat = pix.format() == PixelFmtRGB565 ? ANDROID_BITMAP_FORMAT_RGB_565 : ANDROID_BITMAP_FORMAT_RGBA_8888;
	auto bitmap = jMakeBitmap(env, baseActivity, pix.w(), pix.h(), aFormat);
	if(!bitmap)
	{
		log.error("error allocating bitmap");
		return false;
	}
	void *buffer;
	AndroidBitmap_lockPixels(env, bitmap, &buffer);
	makePixmapView(env, bitmap, buffer, pix.format()).writeConverted(pix, {});
	AndroidBitmap_unlockPixels(env, bitmap);
	auto pathJStr = env->NewStringUTF(path);
	auto writeOK = jWritePNG(env, baseActivity, bitmap, pathJStr);
	if(!writeOK)
	{
		log.error("error writing PNG");
		return false;
	}
	return true;
}

}
