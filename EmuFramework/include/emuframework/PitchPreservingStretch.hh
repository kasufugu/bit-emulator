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

// Pitch-preserving time-stretch for fast-forward audio (prototype).
//
// WSOLA-style time-domain overlap-add: grains of a fixed window are
// taken from the input at an analysis hop of hop*ratio and overlapped
// at a fixed synthesis hop, with a small correlation search around
// the ideal analysis position so consecutive grains join in phase.
// The output therefore runs at 1/ratio of the input duration while
// keeping the original pitch, at any ratio.
//
// Streaming: input is appended in arbitrary chunks and output is
// drained as grains become available. Output lags input by roughly
// one window; the caller's ring buffer absorbs that. All state is
// dropped by reset() (speed back to 1x, stop, flush, format change).

#ifndef IG_USE_MODULE_STD
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>
#endif

namespace EmuEx
{

class PitchPreservingStretch
{
public:
	void reset(int channels_, int rate_)
	{
		channels = channels_;
		rate = rate_;
		window = rate >= 40000 ? 1024 : 512;
		hop = window / 2;
		tolerance = window / 4;
		clear();
	}

	void clear()
	{
		in.clear();
		out.clear();
		outHead = 0;
		tail.clear();
		hasTail = false;
		inBase = 0;
		totalIn = 0;
		nextPos = 0.;
	}

	bool isActive() const { return totalIn > 0; }

	// Append interleaved float frames and generate as many output
	// grains as the buffered input allows. ratio > 1 compresses
	// (fast-forward), ratio < 1 expands.
	void process(const float *samples, size_t frames, double ratio)
	{
		if(!frames || channels <= 0)
			return;
		ratio = std::clamp(ratio, 0.25, 64.);
		in.insert(in.end(), samples, samples + frames * (size_t)channels);
		totalIn += frames;
		while(nextPos + tolerance + window <= (double)totalIn)
		{
			generateGrain();
			nextPos += hop * ratio;
		}
		pruneInput();
		// Never let undrained output grow without bound (caller
		// ring buffer full): drop the oldest frames.
		size_t maxOut = (size_t)std::max(rate, 8000);
		if(availableFrames() > maxOut)
			outHead += (availableFrames() - maxOut) * (size_t)channels;
		compactOut();
	}

	size_t availableFrames() const
	{
		return channels > 0 ? (out.size() - outHead) / (size_t)channels : 0;
	}

	// Copy up to maxFrames interleaved frames to dest, return count.
	size_t read(float *dest, size_t maxFrames)
	{
		size_t frames = std::min(maxFrames, availableFrames());
		if(frames)
		{
			std::copy_n(out.begin() + (ptrdiff_t)outHead, frames * (size_t)channels, dest);
			outHead += frames * (size_t)channels;
			compactOut();
		}
		return frames;
	}

private:
	float windowAt(size_t i) const
	{
		// Hann window; w[i] + w[i + hop] == 1 for hop == window / 2.
		return 0.5f - 0.5f * std::cos(6.283185307179586f * (float)i / (float)(window - 1));
	}

	const float *frameAt(int64_t absPos) const
	{
		return &in[(size_t)(absPos - (int64_t)inBase) * (size_t)channels];
	}

	void generateGrain()
	{
		int64_t ideal = (int64_t)std::llround(nextPos);
		int64_t pos = ideal;
		if(hasTail)
		{
			// SOLA search: offset whose windowed beginning best
			// correlates with the previous grain's overlap tail.
			// Coarse step 2 over the first half of the overlap,
			// then refine, to keep the cost low on weak devices.
			size_t corrLen = (size_t)hop / 2;
			auto score = [&](int64_t cand) -> double
			{
				double corr = 0., energy = 0.;
				for(size_t i = 0; i < corrLen; i++)
				{
					float w = windowAt(i);
					const float *f = frameAt(cand + (int64_t)i);
					for(int ch = 0; ch < channels; ch++)
					{
						double v = (double)f[ch] * w;
						corr += v * tail[i * (size_t)channels + ch];
						energy += v * v;
					}
				}
				return energy > 1e-12 ? corr / std::sqrt(energy) : 0.;
			};
			double best = -1e30;
			for(int64_t d = -tolerance; d <= tolerance; d += 2)
			{
				double s = score(ideal + d);
				if(s > best) { best = s; pos = ideal + d; }
			}
			for(int64_t d = -1; d <= 1; d += 2)
			{
				double s = score(pos + d);
				if(s > best) { best = s; pos += d; }
			}
		}
		size_t outBase = out.size();
		out.resize(outBase + (size_t)hop * (size_t)channels);
		for(size_t i = 0; i < (size_t)hop; i++)
		{
			const float *f = frameAt(pos + (int64_t)i);
			float w = windowAt(i);
			for(int ch = 0; ch < channels; ch++)
			{
				float v = hasTail ? tail[i * (size_t)channels + ch] + f[ch] * w : f[ch];
				out[outBase + i * (size_t)channels + ch] = v;
			}
		}
		tail.assign((size_t)hop * (size_t)channels, 0.f);
		for(size_t i = 0; i < (size_t)hop; i++)
		{
			const float *f = frameAt(pos + hop + (int64_t)i);
			float w = windowAt((size_t)hop + i);
			for(int ch = 0; ch < channels; ch++)
				tail[i * (size_t)channels + ch] = f[ch] * w;
		}
		hasTail = true;
	}

	void pruneInput()
	{
		// Drop input that no future grain can reference.
		int64_t keepFrom = (int64_t)std::floor(nextPos) - tolerance;
		if(keepFrom <= (int64_t)inBase)
			return;
		size_t drop = (size_t)std::min<int64_t>(keepFrom - (int64_t)inBase,
			(int64_t)(in.size() / (size_t)channels));
		if(drop < 4096 && in.size() < (size_t)rate * 4 * (size_t)channels)
			return; // avoid frequent memmoves for small buffers
		in.erase(in.begin(), in.begin() + (ptrdiff_t)(drop * (size_t)channels));
		inBase += drop;
	}

	void compactOut()
	{
		if(outHead == out.size())
		{
			out.clear();
			outHead = 0;
		}
		else if(outHead > 65536)
		{
			out.erase(out.begin(), out.begin() + (ptrdiff_t)outHead);
			outHead = 0;
		}
	}

	std::vector<float> in;
	std::vector<float> out;
	std::vector<float> tail;
	size_t outHead{};
	size_t inBase{};
	uint64_t totalIn{};
	double nextPos{};
	int channels{};
	int rate{};
	int window{1024};
	int hop{512};
	int tolerance{256};
	bool hasTail{};
};

}
