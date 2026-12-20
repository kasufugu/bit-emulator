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

#include <emuframework/EmuSystemTask.hh>
#include <emuframework/EmuApp.hh>
#include <atomic> // PERFDIAG diag3
import imagine;

namespace EmuEx
{

using namespace IG;

constexpr SystemLogger log{"EmuSystemTask"};

// PERFDIAG diag3 (diagnostic-only, remove after measurement): when set by
// Saturn.emu's "Diag: Async Pacing" toggle, the FF budget-pacing path below
// also applies at 1.0x. Default off = current behaviour, other apps unaffected.
static std::atomic<bool> diagAsyncPacingFlag{};
void setDiagAsyncPacing(bool on) { diagAsyncPacingFlag.store(on, std::memory_order_relaxed); }
// PERFDIAG async2 (N64 hybrid, diagnostic-only): keep the normal
// catch-up/advanced-frames path (audio production tempo stays at
// realtime) but drop only the wait-for-present, to separate which
// half of async pacing causes the smoothness vs the audio slowdown.
// Default off = current behaviour, other apps unaffected.
static std::atomic<bool> diagHybridPacingFlag{};
void setDiagHybridPacing(bool on) { diagHybridPacingFlag.store(on, std::memory_order_relaxed); }
// PERFDIAG diag4: with async pacing on, optionally restore the
// wait-for-present (vsync-aligned presentation) that budget pacing skips.
static std::atomic<bool> diagVsyncPresentFlag{};
void setDiagVsyncPresent(bool on) { diagVsyncPresentFlag.store(on, std::memory_order_relaxed); }
// PERFDIAG diag5: with async pacing on, stretch audio to the achieved
// production rate (dynamic rate control) so the ring buffer neither
// drains into underrun gaps nor overflows. Stats for the Saturn log.
static std::atomic<bool> diagDynamicRateFlag{};
void setDiagDynamicRate(bool on) { diagDynamicRateFlag.store(on, std::memory_order_relaxed); }
static std::atomic<int> diagDynStretchPermille{1000};
static std::atomic<int> diagAudioFillPermille{-1};
int diagDynamicRateStretchPermille() { return diagDynStretchPermille.load(std::memory_order_relaxed); }
int diagAudioBufferFillPermille() { return diagAudioFillPermille.load(std::memory_order_relaxed); }
// diag77: pitch-preserving variant of the diag5 control, Async
// Pacing Full only. Same achieved-rate + buffer-fill control, but
// the length change is done by WSOLA in EmuAudio (pitch kept)
// instead of resampling (pitch moves). Pitch Stretch takes
// priority over Dynamic Rate when both are on, so the two never
// adjust at once. Default off = current behaviour.
static std::atomic<bool> diagPitchStretchFlag{};
void setDiagPitchStretch(bool on) { diagPitchStretchFlag.store(on, std::memory_order_relaxed); }
static std::atomic<int> diagPitchStretchPermille{1000};
int diagPitchStretchStretchPermille() { return diagPitchStretchPermille.load(std::memory_order_relaxed); }
// PERFDIAG diag23: count callbacks where the 1.0x async-pacing frame cap
// below trimmed a multi-frame burst (see advanceFrames).
static std::atomic<int> diagAsyncCapEvents{};
int diagAsyncCapEventCount() { return diagAsyncCapEvents.load(std::memory_order_relaxed); }

EmuSystemTask::EmuSystemTask(EmuApp& app_):
	app{app_},
	onFrameUpdate
	{
		[this](FrameParams params)
		{
			bool renderingFrame = advanceFrames(params);
			if(params.isFromRenderer() && !renderingFrame)
			{
				drawWindowNow();
			}
			return true;
		}
	} {}

void EmuSystemTask::start(Window& win)
{
	if(isStarted())
		return;
	win.removeFrameEvents();
	win.setDrawEventEnabled(false); // block UI from posting draws
	shouldWaitForPresent = app.lowLatencyVideo && app.effectiveFrameClockSource() != FrameClockSource::Renderer;
	setWindowInternal(win);
	taskThread = makeThreadSync(
		[this](auto &sem)
		{
			auto threadId = thisThreadId();
			threadId_ = threadId;
			auto eventLoop = EventLoop::makeForThread();
			window().setFrameEventsOnThisThread();
			addOnFrameDelayed();
			bool started = true;
			commandPort.attach(eventLoop, [this, &started](auto msgs)
			{
				for(auto msg : msgs)
				{
					bool threadIsRunning = msg.command.visit(overloaded
					{
						[&](SetWindowCommand& cmd)
						{
							//log.debug("got set window command");
							isSuspended = true;
							removeOnFrame();
							setWindowInternal(*cmd.winPtr);
							addOnFrame();
							msg.semPtr->release();
							suspendSem.acquire();
							return true;
						},
						[&](SuspendCommand&)
						{
							//log.debug("got suspend command");
							isSuspended = true;
							msg.semPtr->release();
							suspendSem.acquire();
							return true;
						},
						[&](ExitCommand&)
						{
							started = false;
							removeOnFrame();
							window().removeFrameEvents();
							threadId_ = 0;
							frameRateConfig = {};
							EventLoop::forThread().stop();
							return false;
						},
					});
					if(!threadIsRunning)
						return false;
				}
				return true;
			});
			sem.release();
			log.info("starting emulation thread:{}, sync present:{}", threadId, shouldWaitForPresent);
			eventLoop.run(started);
			log.info("exiting emulation thread:{}", threadId);
			commandPort.detach();
		});
}

EmuSystemTask::SuspendContext EmuSystemTask::setWindow(Window& win)
{
	assume(!isSuspended);
	if(!isStarted())
		return {};
	commandPort.send({.command = SetWindowCommand{&win}}, MessageReplyMode::wait);
	return {this};
}

void EmuSystemTask::setWindowInternal(Window& win)
{
	winPtr = &win;
	updateSystemFrameRate();
}

void EmuSystemTask::drawWindowNow()
{
	bool shouldWait = setWaitForPresent();
	window().drawNow();
	if(shouldWait)
	{
		framePresentedSem.acquire();
	}
}

EmuSystemTask::SuspendContext EmuSystemTask::suspend()
{
	if(!isStarted() || isSuspended)
		return {};
	//log.info("suspending emulation thread");
	commandPort.send({.command = SuspendCommand{}}, MessageReplyMode::wait);
	return {this};
}

void EmuSystemTask::resume()
{
	if(!isStarted() || !isSuspended)
		return;
	//log.info("resuming emulation thread");
	isSuspended = false;
	suspendSem.release();
}

void EmuSystemTask::stop()
{
	if(!isStarted())
		return;
	if(Config::DEBUG_BUILD)
	{
		auto threadId = thisThreadId();
		log.info("request stop emulation thread:{} from:{}", threadId_, threadId);
		assume(threadId_ != thisThreadId());
	}
	commandPort.send({.command = ExitCommand{}});
	taskThread.join();
	app.flushMainThreadMessages();
	winPtr->setFrameEventsOnThisThread();
	winPtr->setDrawEventEnabled(true); // allow UI to post draws again
	winPtr->setIntendedFrameRate(0);
	winPtr = {};
}

void EmuSystemTask::sendVideoFormatChangedReply(EmuVideo&)
{
	app.videoLayer.onVideoFormatChanged(app.videoEffectPixelFormat());
	app.viewController().placeEmuViews();
}

void EmuSystemTask::sendFrameFinishedReply(EmuVideo&)
{
	window().drawNow();
}

void EmuSystemTask::sendScreenshotReply(bool success)
{
	app.runOnMainThread([&app = app, success](ApplicationContext)
	{
		app.printScreenshotResult(success);
	});
}

OnFrameDelegate EmuSystemTask::onFrameCalibrate()
{
	return [this](FrameParams params)
	{
		if(app.system().frameRateMultiplier != 1.)
			return true;
		frameRateDetector.addFrame(params);
		if(frameRateDetector.hasConsistentRate())
		{
			FrameRate detectedRate{frameRateDetector.estimatedFrameDuration()};
			log.debug("detected frame duration:{} ({}Hz)", detectedRate.duration(), detectedRate.hz());
			detectedFrameRateMap[frameRateDetector.frameDuration()] = detectedRate;
			configFrameRate(detectedRate);
			return false;
		}
		constexpr int maxFramesToProcess = 4096;
		if(frameRateDetector.framesCounted() >= maxFramesToProcess)
		{
			log.warn("unable to detect frame rate");
			return false;
		}
		return true;
	};
}

OnFrameDelegate EmuSystemTask::onFrameDelayed(uint16_t delay)
{
	return [this, delay](FrameParams params)
	{
		if(params.isFromRenderer() || app.video.image())
		{
			drawWindowNow();
		}
		if(delay)
		{
			addOnFrameDelegate(onFrameDelayed(delay - 1));
		}
		else
		{
			addOnFrame();
		}
		return false;
	};
}

void EmuSystemTask::addOnFrameDelegate(OnFrameDelegate onFrame)
{
	window().addOnFrame(onFrame, window().toFrameClockMode(app.frameClockSource, FrameClockUsage::fixedRate));
}

void EmuSystemTask::addOnFrameDelayed()
{
	auto screenRate = screen().frameRate();
	calibrateScreenFrameRate(screenRate);
	// delay before adding onFrame handler to let timestamps stabilize
	addOnFrameDelegate(onFrameDelayed(screenRate.hz() / 4));
}

void EmuSystemTask::addOnFrame()
{
	addOnFrameDelegate(onFrameUpdate);
	savedAdvancedFrames = 0;
}

void EmuSystemTask::removeOnFrame()
{
	auto mode = window().toFrameClockMode(app.frameClockSource, FrameClockUsage::fixedRate);
	window().removeOnFrame(onFrameDelayed(0), mode, DelegateFuncEqualsMode::byFunc);
	window().removeOnFrame(onFrameUpdate, mode);
	window().removeOnFrame(onFrameCalibrate(), FrameClockMode::screen);
}

FrameRate EmuSystemTask::remapScreenFrameRate(FrameRate rate) const
{
	return doIfUsedOr(detectedFrameRateMap, [&](auto& map)
	{
		if(app.effectiveOutputFrameRateMode() == OutputFrameRateMode::Detect)
		{
			auto it = map.find(rate.duration());
			if(it != map.end())
				return it->second;
		}
		return rate;
	},
	[&]()
	{
		if(app.effectiveOutputFrameRateMode() == OutputFrameRateMode::Detect &&
			frameRateDetector.frameDuration() == rate.duration() &&
			frameRateDetector.hasConsistentRate())
		{
			return FrameRate{frameRateDetector.estimatedFrameDuration()};
		}
		return rate;
	});
}

FrameRateConfig EmuSystemTask::configFrameRate(const Screen& screen)
{
	if(app.overrideScreenFrameRate)
	{
		return configFrameRate(remapScreenFrameRate(app.overrideScreenFrameRate));
	}
	else if(app.effectiveOutputFrameRateMode() == OutputFrameRateMode::Detect)
	{
		if constexpr(Config::multipleScreenFrameRates)
		{
			auto rates = screen.supportedFrameRates();
			FrameRate ratesCopy[rates.size()];
			transformN(rates.data(), rates.size(), ratesCopy, [&](auto& r) { return remapScreenFrameRate(r); });
			return configFrameRate(std::span{ratesCopy, rates.size()});
		}
		else
		{
			return configFrameRate(remapScreenFrameRate(screen.frameRate()));
		}
	}
	else
	{
		return configFrameRate(screen.supportedFrameRates());
	}
}

FrameRateConfig EmuSystemTask::configFrameRate(std::span<const FrameRate> supportedRates)
{
	auto &system = app.system();
	auto frameClockSrc = app.effectiveFrameClockSource();
	frameRateConfig = app.outputTimingManager.frameRateConfig(system, supportedRates, frameClockSrc);
	system.configFrameRate(app.audio.format().rate, frameRateConfig.rate.duration());
	system.timing.exactFrameDivisor = 0;
	if(frameRateConfig.refreshMultiplier > 0 && (app.allowBlankFrameInsertion || !app.frameInterval))
	{
		system.timing.exactFrameDivisor = frameClockSrc == FrameClockSource::Timer ? 1 : frameRateConfig.refreshMultiplier;
	}
	if(system.timing.exactFrameDivisor)
		log.info("using exact frame divisor:{}", system.timing.exactFrameDivisor);
	return frameRateConfig;
}

void EmuSystemTask::updateScreenFrameRate(FrameRate rate)
{
	if(!winPtr) [[unlikely]]
		return;
	calibrateScreenFrameRate(rate);
	configFrameRate(remapScreenFrameRate(rate));
}

void EmuSystemTask::updateSystemFrameRate()
{
	if(!winPtr) [[unlikely]]
		return;
	setIntendedFrameRate(configFrameRate(screen()));
}

void EmuSystemTask::calibrateScreenFrameRate(FrameRate rate)
{
	if(!app.system().isActive() ||
		window().evalFrameClockSource(app.frameClockSource, FrameClockUsage::fixedRate) != FrameClockSource::Screen ||
		app.effectiveOutputFrameRateMode() != OutputFrameRateMode::Detect ||
		doIfUsed<bool>(detectedFrameRateMap, [&](auto& map){ return map.contains(rate.duration()); }) ||
		!frameRateDetector.setFrameDuration(rate.duration()))
	{
		window().removeOnFrame(onFrameCalibrate(), FrameClockMode::screen);
	}
	else
	{
		log.info("performing host frame rate detection for screen rate:{}Hz", rate.hz());
		window().addOnFrame(onFrameCalibrate(), FrameClockMode::screen, -1, InsertMode::unique);
	}
}

void EmuSystemTask::setIntendedFrameRate(FrameRateConfig config)
{
	enableBlankFrameInsertion = false;
	if(app.allowBlankFrameInsertion && config.refreshMultiplier > 1 && app.frameInterval <= 1)
	{
		enableBlankFrameInsertion = true;
		if(!app.overrideScreenFrameRate)
		{
			config.rate = config.rate.hz() * config.refreshMultiplier;
			log.info("Multiplied intended frame rate to:{:g}", config.rate.hz());
		}
	}
	window().setIntendedFrameRate(app.overrideScreenFrameRate ? FrameRate{app.overrideScreenFrameRate} :
		app.effectiveFrameClockSource() == FrameClockSource::Timer || config.refreshMultiplier ? config.rate :
		screen().supportedFrameRates().back()); // frame rate doesn't divide evenly in screen's refresh rate, prefer the highest rate
}

bool EmuSystemTask::advanceFrames(FrameParams frameParams)
{
	assume(hasTime(frameParams.time));
	auto &sys = app.system();
	auto &viewCtrl = app.viewController();
	auto *audioPtr = app.audio ? &app.audio : nullptr;
	auto frameInfo = sys.timing.advanceFrames(frameParams);
	int interval = app.frameInterval;
	if(shouldWaitForPresent)
	{
		viewCtrl.presentTime = frameParams.presentTime(interval);
	}
	if(sys.shouldFastForward()) [[unlikely]]
	{
		// for skipping loading on disk-based computers
		if(sys.skipForwardFrames({this}, 20))
		{
			// don't write any audio while skip is in progress
			audioPtr = nullptr;
		}
		frameInfo.advanced = 1;
	}
	if(!frameInfo.advanced)
	{
		if(enableBlankFrameInsertion)
		{
			viewCtrl.drawBlankFrame = true;
			drawWindowNow();
			return true;
		}
		return false;
	}
	bool allowFrameSkip = interval || sys.frameRateMultiplier != 1.;
	if(frameInfo.advanced + savedAdvancedFrames < interval)
	{
		// running at a lower target fps
		savedAdvancedFrames += frameInfo.advanced;
	}
	else
	{
		savedAdvancedFrames = 0;
		if(!allowFrameSkip)
		{
			frameInfo.advanced = 1;
		}
		if(frameInfo.advanced > 1 && frameParams.elapsedFrames() > 1)
		{
			if(sys.frameRateMultiplier == 1.)
			{
				app.frameTimingStats.missedFrameCallbacks += frameInfo.advanced - 1;
			}
			viewCtrl.presentTime = {};
		}
	}
	assume(frameInfo.advanced > 0);
	// cap advanced frames if we're falling behind
	if(frameInfo.duration > Milliseconds{70})
		frameInfo.advanced = std::min(frameInfo.advanced, 4);
	const bool fastForward = sys.frameRateMultiplier > 1.;
	// PERFDIAG diag3: optionally apply the same budget pacing at 1.0x
	const bool diagAsyncPacing = !fastForward && sys.frameRateMultiplier == 1.
		&& diagAsyncPacingFlag.load(std::memory_order_relaxed);
	const bool budgetPacing = fastForward || diagAsyncPacing;
	// PERFDIAG async2: hybrid pacing (full async takes priority).
	// Not budget pacing: advanced/catch-up frames run as normal,
	// only the present wait below is dropped.
	const bool diagHybridPacing = !fastForward && sys.frameRateMultiplier == 1.
		&& !diagAsyncPacing
		&& diagHybridPacingFlag.load(std::memory_order_relaxed);
	if(diagHybridPacing)
		viewCtrl.presentTime = {};
	// PERFDIAG diag4: async pacing + vsync-aligned presentation
	const bool diagVsyncPresent = diagAsyncPacing
		&& diagVsyncPresentFlag.load(std::memory_order_relaxed);
	if(budgetPacing)
	{
		// Budget pacing: on heavy systems the wall-clock target can demand
		// more frames per vsync than the CPU can deliver, and the resulting
		// lateness debt chains into judder at any multiplier. Instead, run
		// only as many frames as fit in this vsync's time budget (based on
		// the measured per-frame cost) and forgive the rest: dropped frames
		// are not repaid later, so playback stays at a steady, slightly
		// slower-than-target tempo. A capped credit carries fractional
		// budget between callbacks so speeds between whole frames-per-vsync
		// (e.g. 1.5x) are still reachable on average.
		viewCtrl.presentTime = {};
		// Respect the user's "Sound During Fast/Slow Mode" setting: only
		// when they have FF sound off do we stop generating audio at all
		// (saving the generation/resampling cost). Otherwise audio is
		// always generated, and thinning follows the effective speed
		// actually achieved (below), not the target multiplier.
		// PERFDIAG diag3: at 1.0x keep the audio path exactly as-is
		if(fastForward && audioPtr && !audioPtr->isEnabledDuringAltSpeed())
			audioPtr = nullptr;
		// PERFDIAG diag23: same 1.0x cap before any frame cost has been
		// measured (the budget block below only runs once ffFrameCostNs
		// is known; until then frameInfo.advanced would pass through).
		if(diagAsyncPacing && frameInfo.advanced > 1)
		{
			double nominal = double(duration_cast<Nanoseconds>(frameParams.duration).count())
				* sys.frameRate().hz() / 1e9;
			int cap = nominal > 1. ? int(std::ceil(nominal)) : 1;
			if(frameInfo.advanced > cap)
			{
				frameInfo.advanced = cap;
				diagAsyncCapEvents.fetch_add(1, std::memory_order_relaxed);
			}
		}
		if(ffFrameCostNs > 0.)
		{
			double budgetNs = double(duration_cast<Nanoseconds>(frameParams.duration).count()) * 0.95;
			if(budgetNs <= 0.)
				budgetNs = double(duration_cast<Nanoseconds>(frameInfo.duration).count()) * 0.95;
			if(budgetNs > 0.)
			{
				// Drawn and skip (undrawn) frames cost differently: a skip
				// frame omits video rendering/commit, so on heavy systems
				// it can be much cheaper. Budget with both costs: running
				// n frames in one callback costs (n-1) skip + 1 drawn.
				// Until a skip frame has been measured, estimate it at
				// 55% of a drawn frame so the first multi-frame callback
				// can happen and provide the measurement.
				double skipCostNs = ffSkipCostNs > 0. ? ffSkipCostNs : ffFrameCostNs * 0.55;
				ffBudgetCreditNs = std::min(ffBudgetCreditNs + budgetNs,
					budgetNs + ffFrameCostNs + skipCostNs);
				int frames = 1;
				while(frames < frameInfo.advanced &&
					double(frames) * skipCostNs + ffFrameCostNs <= ffBudgetCreditNs)
					frames++;
				ffBudgetCreditNs -= double(frames - 1) * skipCostNs + ffFrameCostNs;
				// PERFDIAG diag23: at 1.0x async pacing, cap the frames run
				// in one callback to the nominal count for this interval.
				// Without this, lateness debt (frameInfo.advanced > 1 after
				// a hitch) plus accumulated budget credit lets a light game
				// burst several guest frames into one vsync: average fps
				// stays ~60, but input is sampled across the burst (one
				// press registers multiple times) and animation jumps,
				// which reads as fast-forward. Heavy games never burst
				// because one frame already exceeds the budget. The debt
				// is forgiven, matching async pacing's design; FF
				// (frameRateMultiplier > 1) is uncapped as before.
				if(diagAsyncPacing)
				{
					double nominal = double(duration_cast<Nanoseconds>(frameParams.duration).count())
						* sys.frameRate().hz() / 1e9;
					int cap = nominal > 1. ? int(std::ceil(nominal)) : 1;
					if(frames > cap)
					{
						frames = cap;
						diagAsyncCapEvents.fetch_add(1, std::memory_order_relaxed);
					}
					// don't bank credit toward a later burst either
					ffBudgetCreditNs = std::min(ffBudgetCreditNs, budgetNs);
				}
				frameInfo.advanced = frames;
				// Effective speed of this callback: frames run relative to
				// the nominal frames for this vsync interval at 1x. Audio
				// thinning follows this so written audio matches produced
				// frames even when the target multiplier is unreachable
				// (previously thinning by the target left gaps/underruns).
				double nominalFrames = double(duration_cast<Nanoseconds>(frameParams.duration).count())
					* sys.frameRate().hz() / 1e9;
				if(nominalFrames <= 0.)
					nominalFrames = 1.;
				double effective = double(frames) / nominalFrames;
				// PERFDIAG diag3: at 1.0x leave audio speed handling untouched
				if(fastForward && audioPtr)
					audioPtr->setEffectiveSpeedMultiplier(effective);
				// PERFDIAG diag5: dynamic rate control at 1.0x async pacing.
				// Audio is produced at the achieved frame rate (~49/60 = 0.82x
				// realtime on VF2), so a +-2% trim alone cannot stop the ring
				// buffer draining into underrun gaps: the base stretch must
				// match the production rate. writeFrames() divides the frame
				// count by the effective multiplier, so feeding it the smoothed
				// achieved rate stretches each frame's audio to realtime
				// (pitch drops by the same ratio; that is the trade being
				// measured). A +-2% buffer-fill trim on top keeps the fill
				// near target against drift.
				if(diagAsyncPacing && audioPtr)
				{
					// diag77: Pitch Stretch wins over Dynamic Rate.
					const bool diagPitchStretch = diagPitchStretchFlag.load(std::memory_order_relaxed);
					if(diagPitchStretch || diagDynamicRateFlag.load(std::memory_order_relaxed))
					{
						// frameParams.duration is the nominal frame duration,
						// so measure the achieved production rate directly:
						// frames run per wall-clock time vs the nominal rate
						static double smoothedEffective{};
						static SteadyClockTimePoint lastDynRateTime{};
						double deltaSec = lastDynRateTime.time_since_epoch().count()
							? double(duration_cast<Nanoseconds>(frameParams.time - lastDynRateTime).count()) / 1e9
							: 0.;
						lastDynRateTime = frameParams.time;
						if(deltaSec > 0. && deltaSec < 0.2)
						{
							double achieved = double(frames) / (deltaSec * sys.frameRate().hz());
							double clamped = std::clamp(achieved, 0.7, 1.);
							smoothedEffective = smoothedEffective > 0.
								? smoothedEffective + (clamped - smoothedEffective) * 0.05
								: clamped;
						}
						if(smoothedEffective <= 0.)
							smoothedEffective = 1.;
						double fill = audioPtr->framesCapacity()
							? double(audioPtr->framesWritten()) / double(audioPtr->framesCapacity())
							: 0.66;
						// target fill ~2/3 of capacity (soundBuffers=2 of
						// target+increment); low fill -> smaller multiplier
						// -> more output frames -> slower playback
						double trim = std::clamp(1. + (fill - 0.66) * 0.08, 0.98, 1.02);
						double adjusted = std::clamp(smoothedEffective * trim, 0.7, 1.);
						if(diagPitchStretch)
						{
							// diag77: expand by 1/adjusted via WSOLA;
							// keep the resample path at 1 so pitch is
							// untouched. Clamp tighter than diag5's
							// 0.7 floor: a few % is the expected range
							// now that the core runs near realtime.
							double ratio = std::clamp(adjusted, 0.85, 1.);
							audioPtr->setEffectiveSpeedMultiplier(1.);
							audioPtr->setDiagPitchStretchRatio(ratio < 1. ? ratio : 0.);
							diagPitchStretchPermille.store(int(1000. / ratio), std::memory_order_relaxed);
							diagDynStretchPermille.store(1000, std::memory_order_relaxed);
						}
						else
						{
							audioPtr->setDiagPitchStretchRatio(0.);
							audioPtr->setEffectiveSpeedMultiplier(adjusted);
							diagDynStretchPermille.store(int(1000. / adjusted), std::memory_order_relaxed);
							diagPitchStretchPermille.store(1000, std::memory_order_relaxed);
						}
						diagAudioFillPermille.store(int(fill * 1000.), std::memory_order_relaxed);
					}
					else
					{
						audioPtr->setDiagPitchStretchRatio(0.);
						audioPtr->setEffectiveSpeedMultiplier(1.);
						diagDynStretchPermille.store(1000, std::memory_order_relaxed);
						diagPitchStretchPermille.store(1000, std::memory_order_relaxed);
					}
				}
			}
		}
	}
	else
	{
		ffBudgetCreditNs = 0.;
		// PERFDIAG diag5: undo any dynamic-rate stretch when leaving
		// async pacing at 1.0x (FF sets its own effective multiplier)
		if(!fastForward && sys.frameRateMultiplier == 1. && audioPtr)
		{
			audioPtr->setEffectiveSpeedMultiplier(1.);
			audioPtr->setDiagPitchStretchRatio(0.); // diag77
			diagPitchStretchPermille.store(1000, std::memory_order_relaxed);
		}
	}
	EmuVideo *videoPtr = savedAdvancedFrames ? nullptr : &app.video;
	bool shouldWait{};
	if(videoPtr)
	{
		app.record(FrameTimingStatEvent::startOfFrame, frameParams.time);
		app.record(FrameTimingStatEvent::startOfEmulation);
		// Don't block on present while fast-forwarding: the low-latency
		// wait only adds to the lateness chain when frames overrun.
		shouldWait = setWaitForPresent() && (!budgetPacing || diagVsyncPresent)
			&& !diagHybridPacing;
		if((budgetPacing && !diagVsyncPresent) || diagHybridPacing)
			waitingForPresent_ = false;
	}
	//log.debug("running {} frame(s), skip:{}", frameInfo.advanced, !videoPtr);
	if(budgetPacing)
	{
		// Measure skip and drawn frame costs separately (runFrames runs
		// advanced-1 skip frames then 1 drawn frame).
		if(frameInfo.advanced > 1)
		{
			auto skipStart = SteadyClock::now();
			sys.skipFrames({this}, frameInfo.advanced - 1, audioPtr);
			double perSkipNs = double(duration_cast<Nanoseconds>(SteadyClock::now() - skipStart).count())
				/ (frameInfo.advanced - 1);
			ffSkipCostNs = ffSkipCostNs > 0. ? ffSkipCostNs * 0.8 + perSkipNs * 0.2 : perSkipNs;
		}
		auto runStart = SteadyClock::now();
		sys.runFrames({this}, videoPtr, audioPtr, 1);
		double perFrameNs = double(duration_cast<Nanoseconds>(SteadyClock::now() - runStart).count());
		ffFrameCostNs = ffFrameCostNs > 0. ? ffFrameCostNs * 0.8 + perFrameNs * 0.2 : perFrameNs;
	}
	else
	{
		sys.runFrames({this}, videoPtr, audioPtr, frameInfo.advanced);
	}
	app.inputManager.turboActions.update(app);
	if(!videoPtr)
		return false;
	app.record(FrameTimingStatEvent::waitForPresent);
	if(shouldWait)
	{
		framePresentedSem.acquire();
	}
	auto endFrameTime = SteadyClock::now();
	app.reportFrameWorkDuration(endFrameTime - frameParams.time);
	app.record(FrameTimingStatEvent::endOfFrame, endFrameTime);
	viewCtrl.emuView.setFrameTimingStats({.stats{app.frameTimingStats}, .lastFrameTime{frameParams.lastTime},
		.inputRate{sys.frameRate()}, .outputRate{frameRateConfig.rate}});
	return true;
}

void EmuSystemTask::notifyWindowPresented()
{
	if(waitingForPresent_)
	{
		waitingForPresent_ = false;
		framePresentedSem.release();
	}
}

bool FrameRateDetector::addFrame(FrameParams params)
{
	if(!hasTime(params.lastTime))
	{
		return false;
	}
	auto delta = params.delta();
	if(!isWithinThreshold(delta.count(), frameDuration_.count(), Nanoseconds{200000}.count()))
	{
		//log.debug("filtered delta:{} ({}Hz)", delta, toHz(delta));
		return false;
	}
	auto prevEstimate = frameDurations ? estimatedFrameDuration() : SteadyClockDuration{};
	allFrameDurations += delta;
	frameDurations++;
	auto estimate = estimatedFrameDuration();
	if(isWithinThreshold(prevEstimate.count(), estimate.count(), Nanoseconds{16}.count()))
	{
		consistentDurations++;
		//log.debug("consistent frame durations:{}", consistentDurations);
	}
	else
	{
		consistentDurations = {};
	}
	return true;
}

}
