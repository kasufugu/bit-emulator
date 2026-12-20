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

#include <emuframework/EmuOptions.hh>
#include <emuframework/PitchPreservingStretch.hh>
#ifndef IG_USE_MODULE_IMAGINE
#include <imagine/audio/OutputStream.hh>
#include <imagine/audio/Manager.hh>
#include <imagine/time/Time.hh>
#include <imagine/util/container/RingBuffer.hh>
#include <imagine/util/used.hh>
#endif
#ifndef IG_USE_MODULE_STD
#include <memory>
#include <atomic>
#endif

#ifndef IG_USE_MODULE_IMAGINE
namespace IG
{
class MapIO;
class FileIO;
}
#endif

namespace EmuEx
{

using namespace IG;

struct AudioFlags
{
	uint8_t
	enabled{},
	enabledDuringAltSpeed{};

	constexpr bool operator ==(AudioFlags const &) const = default;
};

inline constexpr AudioFlags defaultAudioFlags{.enabled = 1, .enabledDuringAltSpeed = 1};

// diag77: audio ring-buffer size multiplier probe (1 = normal,
// 2 = Large, 4 = XLarge). Applied in EmuAudio::start(), i.e. on
// resume / content reload. Default 1 = current behaviour.
void setDiagAudioBufferMultiplier(int mult);
int diagAudioBufferMultiplier();

class EmuAudio
{
public:
	enum class AudioWriteState : uint8_t
	{
		BUFFER,
		ACTIVE,
		UNDERRUN,
		MULTI_UNDERRUN
	};

	EmuAudio(ApplicationContext);
	void open();
	void start(FloatSeconds bufferDuration);
	void stop();
	void close();
	void flush();
	void writeFrames(const void *samples, size_t framesToWrite);
	void setRate(int rate);
	int rate() const { return rate_; }
	int maxRate() const { return defaultRate; }
	void setStereo(bool on);
	void setSpeedMultiplier(double speed);
	// Actual playback speed achieved (may be below the target multiplier
	// on heavy systems during fast-forward). Audio thinning in
	// writeFrames() follows this, not the target, so the amount of
	// audio written matches the frames actually produced.
	void setEffectiveSpeedMultiplier(double speed) { effectiveSpeedMultiplier = speed; }
	// diag77: pitch-preserving stretch at 1x (Async Pacing Full only,
	// driven by EmuSystemTask's dynamic-rate control). Ratio < 1
	// expands the audio duration without changing pitch; 0 = off.
	void setDiagPitchStretchRatio(double ratio)
	{
		if(ratio <= 0. && diagPitchStretchRatio > 0.)
		{
			diagStretch.clear();
		}
		diagPitchStretchRatio = ratio;
	}
	float volume() const { return currentVolume; }
	bool setMaxVolume(int8_t vol);
	int8_t maxVolume() const { return std::round(maxVolume_ * 100.f); }
	void setOutputAPI(Audio::Api);
	Audio::Api outputAPI() const { return audioAPI; }
	void setEnabled(bool on);
	bool isEnabled() const;
	void setEnabledDuringAltSpeed(bool on);
	bool isEnabledDuringAltSpeed() const;
	Audio::Format format() const;
	explicit operator bool() const { return bool(rBuff.capacity()); }
	void writeConfig(FileIO &) const;
	bool readConfig(MapIO &, unsigned key);

	Audio::Manager manager;
protected:
	Audio::OutputStream audioStream;
	RingBuffer<uint8_t, RingBufferConf{.mirrored = true}> rBuff;
	SteadyClockTimePoint lastUnderrunTime{};
	double speedMultiplier{1.};
	double effectiveSpeedMultiplier{1.};
	// Pitch-preserving time-stretch state for fast-forward audio.
	PitchPreservingStretch ffStretch;
	bool ffStretchLogged{};
	// diag77: separate stretch state for the 1x Full-pacing probe so
	// it never shares state with the fast-forward path.
	PitchPreservingStretch diagStretch;
	double diagPitchStretchRatio{};
	size_t targetBufferFillBytes{};
	size_t bufferIncrementBytes{};
	int defaultRate;
	int rate_;
	float maxVolume_{1.};
	float currentVolume{1.};
	std::atomic<AudioWriteState> audioWriteState{AudioWriteState::BUFFER};
	int8_t channels{2};
	AudioFlags flags{defaultAudioFlags};
	ConditionalMember<Audio::Config::MULTIPLE_SYSTEM_APIS, Audio::Api> audioAPI{};
	bool addSoundBuffersOnUnderrun{};
public:
	bool addSoundBuffersOnUnderrunSetting{};
	Property<int8_t, CFGKEY_SOUND_BUFFERS,
	{
		.defaultValue = 2, .isValid = isValidWithMinMax<1, 7>
	}> soundBuffers;

	size_t framesFree() const;
	size_t framesWritten() const;
	size_t framesCapacity() const;
	bool shouldStartAudioWrites(size_t bytesToWrite = 0) const;
	void resizeAudioBuffer(size_t targetBufferFillBytes);
	void updateVolume();
	void updateAddBuffersOnUnderrun();
};

}
