#pragma once

#include <Audio.h>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <ResamplingSdReader.h>
#include <AudioEventResponder.h>
#include <PlaybackCriticalSection.h>
#include "../extern/f32/AudioStream_F32.h"

// Two ordinary SD readers. A standby reader is prepared before a transition,
// and the audio ISR only advances playheads and their gain envelopes.
class AudioRegionPlayer_F32 : public AudioStream_F32,
                             public newdigate::AudioEventResponder {
public:
  enum LoopMode : uint8_t { ONCE, REPEAT, PINGPONG };
  using LoadError = newdigate::PlaybackLoadError;

  AudioRegionPlayer_F32() : AudioStream_F32(0, nullptr, 0, nullptr) {
    for (auto& h : heads) {
      h.reader.begin();
      h.reader.setStreamingRegion(true);
      h.reader.setInterpolationType(resampleinterpolation_quadratic);
      h.reader.setBufferInPSRAM(false);
    }
  }

  ~AudioRegionPlayer_F32() { close(); detach(); }

  bool load(const char* path) {
    if (isPlaying() || transitioning()) return false;
    disableResponse();
    attachReload();
    const bool ok = open(heads[current], path);
    enableResponse();
    return ok;
  }

  LoadError getLoadError() const { return error; }

  // Regions are specified in thousandths of the file/remaining file length.
  bool startRegion(const char* path, int start, int length, float rate,
                   uint32_t fade, uint8_t mode, uint32_t attack, bool trigger) {
    error = LoadError::None;
    int old, next;
    bool overlap, bounce, usePrepared;
    float nextRate;
    {
      AudioLock lock;
      if (transitioning()) return false;
      old = current;
      overlap = heads[old].active;
      bounce = !trigger && mode == PINGPONG && !heads[old].bounce;
      nextRate = bounce ? -rate : rate;
      const Head& standby = heads[1 - old];
      const bool standbyMatches = standby.prepared && standby.start == start &&
          standby.length == length && !strcmp(standby.path, path) &&
          sameDirection(standby.rate, nextRate);
      next = overlap || standbyMatches ? 1 - old : old;
      Head& h = heads[next];
      usePrepared = h.prepared && h.start == start && h.length == length &&
                    !strcmp(h.path, path) && sameDirection(h.rate, nextRate);
      // Claim the silent standby before any file IO; the audio ISR cannot
      // promote it for a natural loop while we are preparing a new file.
      h.prepared = false;
      h.gain.set(0.0f, 0.0f, 0);
    }
    Head& h = heads[next];
    disableResponse();
    attachReload();
    if (!usePrepared) {
      if (overlap) heads[old].reader.triggerReload();
      if (!prepare(h, path, start, length, nextRate, bounce)) {
        enableResponse();
        return false;
      }
    }
    h.rate = nextRate;
    h.bounce = bounce;
    h.reader.setPlaybackRate(nextRate);

    // The first same-file retrigger or loop should not have to open a WAV
    // while the old head is audible. A failed standby allocation is nonfatal.
    if (!overlap && fade && trigger) {
      Head& spare = heads[1 - next];
      spare.prepared = false;
      const bool standbyBounce = mode == PINGPONG && !bounce;
      const float standbyRate = standbyBounce ? -rate : rate;
      spare.prepared = prepare(spare, path, start, length, standbyRate, standbyBounce);
      if (!spare.prepared) retryAt = millis() + 100;
    }

    {
      // Preparation is complete. Publish both head gains and the active
      // head index together; neither control nor audio ISR may split this.
      AudioLock lock;
      baseRate.store(rate);
      fadeTarget.store(fade);
      loopMode.store(mode);
      if (overlap) {
        // Ignore normal Attack and Release on a trigger/file change.
        // Transfer the actual transport gain into the outgoing VCA so
        // returning the shared envelope to unity cannot cause a gain step.
        heads[old].gain.value *= transportGain.value;
        transportGain.set(1.0f, 1.0f, 0);
        releasing = false;
        beginCrossfade(next, fade, false);
      } else {
        lastUpdateMicros = 0;
        const uint32_t inFade = limitToHalf(fade, h.reader.regionDurationFrames(h.rate));
        if (trigger) {
          transportGain.set(0.0f, 1.0f, attack ? attack : inFade);
          currentGain = gainTarget.load();
          releasing = false;
          h.gain.set(1.0f, 1.0f, 0);
        } else {
          // A missed standby or XFade=Off: restart without resetting Attack.
          h.gain.set(0.0f, 1.0f, inFade);
        }
        h.retire = false;
        h.active = true;
        current = next;
      }
    }
    error = LoadError::None;
    enableResponse();
    return true;
  }

  void setPlaybackRate(float rate) { baseRate.store(rate); }
  void setEnvelopeGain(float gain) { gainTarget.store(gain); }
  void setRegionFadeFrames(uint32_t frames) { fadeTarget.store(frames); }
  void setLoopMode(uint8_t mode) { loopMode.store(mode); }

  void releaseEnvelope(uint32_t frames) {
    AudioLock lock;
    releasing = true;
    transportGain.to(0.0f, frames);
    if (!frames)
      for (auto& h : heads) h.active = false;
  }

  bool isReleasing() const { return releasing; }
  bool releaseComplete() const {
    AudioLock lock;
    return releasing && transportGain.value <= 0.0f;
  }
  bool isPlaying() const { return heads[current].active; }
  bool transitioning() const { return heads[1 - current].active; }
  bool playbackReverse() const {
    return heads[current].bounce ^ (baseRate.load() < 0.0f);
  }
  uint32_t positionMillis() { return heads[current].reader.positionMillis(); }

  // Foreground only: safe between completed SD calls on a different file.
  // Keep audible heads supplied during directory scans and cold WAV loads.
  void refillActive() {
    disableResponse();
    for (auto& h : heads)
      if (h.active) h.reader.triggerReload();
    enableResponse();
  }

  // Prepare the next cycle as soon as the old head retires. Reuse its SD
  // window when possible. No loop restart, allocation or file access in update.
  void service(int start, int length) {
    int active, spare;
    bool bounce, capture = false;
    float rate;
    const uint32_t fade = fadeTarget.load();
    {
      AudioLock lock;
      active = current;
      spare = 1 - active;
      if (!heads[active].active || heads[spare].active) return;
      const uint8_t mode = loopMode.load();
      bounce = mode == PINGPONG && !heads[active].bounce;
      rate = bounce ? -baseRate.load() : baseRate.load();
      Head& h = heads[spare];
      if (fade && h.prepared && h.bounce == bounce &&
          sameDirection(h.rate, rate)) {
        // Leave the standby ready for retriggers. For a changing Start or
        // Length CV, capture once shortly before a natural loop seam, with
        // enough lead to seek/preload outside the audio interrupt.
        if (mode == ONCE || h.loopCaptured) return;
        const auto& fg = heads[active];
        const uint32_t width = limitLoopFade(fade, fg.reader.regionDurationFrames(fg.rate));
        const uint32_t remaining = fg.reader.remainingRegionFrames(fg.rate);
        const uint32_t lead = uint32_t(AUDIO_SAMPLE_RATE_EXACT * 0.06f);
        if (remaining > width + lead) return;
        h.loopCaptured = true;
        if (remaining <= width + 2 * AUDIO_BLOCK_SAMPLES ||
            (h.start == start && h.length == length)) return;
        capture = true;
      }
      if (fade && int32_t(millis() - retryAt) < 0) return;
      h.prepared = false;
    }
    Head& h = heads[spare];
    disableResponse();
    if (!fade) {
      if (h.loaded) clear(h);
    } else {
      // Refill the audible head first, before touching the standby file.
      heads[active].reader.triggerReload();
      const bool ok = prepare(h, heads[active].path, start, length, rate, bounce);
      {
        AudioLock lock;
        h.prepared = ok;
        h.loopCaptured = capture;
      }
      if (!ok) retryAt = millis() + 100;
    }
    enableResponse();
  }

  // IndexableFile returns zero for a missing streaming block. Expose this
  // separately from the envelopes so SD underruns can be diagnosed.
  bool loopMissed() { return missedLoop.exchange(false); }
  bool updateLate() { return lateUpdate.exchange(false); }
  bool blockAllocationFailed() { return audioBlockMiss.exchange(false); }

  bool bufferUnderrun() {
    AudioLock lock;
    bool missed = false;
    for (auto& h : heads) {
      if (!h.loaded) continue;
      const size_t misses = h.reader.getBufferSize();
      missed |= misses != h.misses;
      h.misses = misses;
    }
    return missed;
  }

  void stop() {
    {
      AudioLock lock;
      for (auto& h : heads) {
        h.active = h.prepared = false;
        h.retire = false;
        h.gain.set(0.0f, 0.0f, 0);
      }
      transportGain.set(0.0f, 0.0f, 0);
      releasing = false;
      missedLoop.store(false);
      lateUpdate.store(false);
      audioBlockMiss.store(false);
      lastUpdateMicros = 0;
    }
    disableResponse();
    for (auto& h : heads) h.reader.stop();
    clear(heads[1 - current]);
    retryAt = millis();
    enableResponse();
  }

  void close() {
    stop();
    disableResponse();
    for (auto& h : heads) clear(h);
    enableResponse();
  }

  void update() override {
    if (!isPlaying() && !transitioning()) {
      lastUpdateMicros = 0;
      return;
    }
    const uint32_t now = micros();
    const uint32_t lateLimit = uint32_t(1.5f * AUDIO_BLOCK_SAMPLES * 1000000.0f / AUDIO_SAMPLE_RATE_EXACT);
    if (lastUpdateMicros && uint32_t(now - lastUpdateMicros) > lateLimit)
      lateUpdate.store(true);
    lastUpdateMicros = now;
    audio_block_f32_t* left = allocate_f32();
    audio_block_f32_t* right = allocate_f32();
    if (!left || !right) {
      audioBlockMiss.store(true);
      if (left) release(left);
      if (right) release(right);
      triggerEvent(0, this);
      return;
    }
    for (unsigned i = 0; i < AUDIO_BLOCK_SAMPLES; ++i)
      left->data[i] = right->data[i] = 0.0f;

    // Split an audio block at the actual start/end of an overlap. In
    // particular, the natural loop must not wait for the applet mainloop.
    unsigned offset = 0;
    while (offset < AUDIO_BLOCK_SAMPLES && (isPlaying() || transitioning())) {
      unsigned count = AUDIO_BLOCK_SAMPLES - offset;
      Head& foreground = heads[current];
      Head& spare = heads[1 - current];
      if (foreground.active && !spare.active) {
        const uint8_t mode = loopMode.load();
        foreground.bounce = mode == PINGPONG && foreground.bounce;
        foreground.rate = foreground.bounce ? -baseRate.load() : baseRate.load();
        foreground.reader.setPlaybackRate(foreground.rate);
        const uint32_t remaining = foreground.reader.remainingRegionFrames(foreground.rate);
        if (!remaining) {
          foreground.active = false;
          break;
        }

        const uint32_t fade = fadeTarget.load();
        if (fade && !foreground.retire) {
          uint32_t width = limitToHalf(fade, foreground.reader.regionDurationFrames(foreground.rate));
          const bool nextBounce = mode == PINGPONG && !foreground.bounce;
          const float nextRate = nextBounce ? -baseRate.load() : baseRate.load();
          const bool canLoop = mode != ONCE && spare.prepared &&
                               spare.bounce == nextBounce &&
                               sameDirection(spare.rate, nextRate);
          if (mode != ONCE)
            width = limitLoopFade(width, foreground.reader.regionDurationFrames(foreground.rate));
          if (canLoop)
            width = limitLoopFade(width, spare.reader.regionDurationFrames(nextRate));

          if (remaining <= width) {
            if (canLoop) {
              spare.rate = nextRate;
              spare.reader.setPlaybackRate(nextRate);
              beginCrossfade(1 - current, remaining, true);
              continue;
            }
            // One-shot ending, or the next reader was not ready. Fade to
            // zero rather than cutting a nonzero sample at the region end.
            if (mode != ONCE) missedLoop.store(true);
            foreground.gain.to(0.0f, remaining);
            foreground.retire = true;
          } else if (remaining - width < count) {
            count = remaining - width;
          }
        }
        if (remaining < count) count = remaining;
      } else if (spare.active && spare.retire && spare.gain.remaining &&
                 spare.gain.remaining < count) {
        count = spare.gain.remaining;
      }

      for (auto& h : heads)
        if (h.active) render(h, left->data + offset, right->data + offset, count);
      offset += count;
    }

    // Normal Attack/Release runs independently of a natural loop overlap.
    const float target = gainTarget.load();
    const float step = (target - currentGain) / AUDIO_BLOCK_SAMPLES;
    for (unsigned i = 0; i < AUDIO_BLOCK_SAMPLES; ++i) {
      const float gain = transportGain.next() * currentGain;
      left->data[i] *= gain;
      right->data[i] *= gain;
      currentGain += step;
    }
    currentGain = target;
    if (releasing && !transportGain.remaining && transportGain.value == 0.0f)
      for (auto& h : heads) h.active = false;
    transmit(left, 0);
    transmit(right, 1);
    release(left);
    release(right);
    if (isPlaying() || transitioning()) triggerEvent(0, this);
  }

private:
  using AudioLock = newdigate::PlaybackCriticalSection;

  struct Ramp {
    float value = 0.0f, target = 0.0f, step = 0.0f;
    uint32_t remaining = 0;
    void set(float from, float toValue, uint32_t frames) {
      value = from;
      to(toValue, frames);
    }
    void to(float toValue, uint32_t frames) {
      target = toValue;
      remaining = frames;
      step = frames > 1 ? (target - value) / (frames - 1) : 0.0f;
      if (frames <= 1) {
        value = target;
        remaining = 0;
      }
    }
    float next() {
      const float result = value;
      if (remaining) {
        --remaining;
        value = remaining > 1 ? value + step : target;
      }
      return result;
    }
  };

  struct Head {
    newdigate::ResamplingSdReader reader;
    char path[280] = {};
    Ramp gain;
    int start = 0, length = 0;
    float rate = 1.0f;
    size_t misses = 0;
    volatile bool active = false, prepared = false;
    bool retire = false, loaded = false, bounce = false, loopCaptured = false;
  };

  Head heads[2];
  Ramp transportGain;
  volatile int current = 0;
  volatile bool releasing = false;
  bool attached = false;
  uint32_t retryAt = 0;
  LoadError error = LoadError::None;
  std::atomic<float> baseRate{1.0f}, gainTarget{1.0f};
  std::atomic<uint32_t> fadeTarget{0};
  std::atomic<uint8_t> loopMode{ONCE};
  std::atomic<bool> missedLoop{false}, lateUpdate{false}, audioBlockMiss{false};
  uint32_t lastUpdateMicros = 0;
  float currentGain = 1.0f;

  static bool sameDirection(float a, float b) { return (a < 0.0f) == (b < 0.0f); }
  static uint32_t limitToHalf(uint32_t fade, uint32_t duration) {
    const uint32_t half = duration > 1 ? duration / 2 : 1;
    return fade < half ? fade : half;
  }

  static uint32_t limitLoopFade(uint32_t fade, uint32_t duration) {
    // Two readers cannot sustain more than half-region overlap. Leave a
    // small non-overlap interval to prepare the retired reader as well.
    const uint32_t lead = uint32_t(AUDIO_SAMPLE_RATE_EXACT * 0.02f);
    const uint32_t third = duration / 3;
    const uint32_t rearm = third < lead ? third : lead;
    return limitToHalf(fade, duration - rearm);
  }

  // Called from update, or with its interrupt suspended. No SD operations.
  void beginCrossfade(int next, uint32_t fade, bool natural) {
    Head& old = heads[current];
    Head& incoming = heads[next];
    const uint32_t available = old.active ? old.reader.remainingRegionFrames(old.rate) : 0;
    const uint32_t outFade = fade < available ? fade : available;
    const uint32_t inFade = natural ? outFade
        : limitToHalf(fade, incoming.reader.regionDurationFrames(incoming.rate));
    if (old.active) {
      old.retire = true;
      old.gain.to(0.0f, outFade);
      if (!outFade) old.active = false;
    }
    incoming.prepared = false;
    incoming.retire = false;
    incoming.gain.set(0.0f, 1.0f, inFade);
    incoming.active = true;
    current = next;
  }

  void attachReload() {
    if (attached) return;
    if (getForceResponse()) attachPolled(reloadEvent);
    else attach(reloadEvent);
    updateResponse();
    attached = true;
  }

  static void reloadEvent(EventResponderRef event) {
    auto* self = static_cast<AudioRegionPlayer_F32*>(event.getData());
    self->refillActive();
  }

  void clear(Head& h) {
    h.reader.close();
    h.loaded = h.prepared = false;
    h.path[0] = '\0';
    h.misses = 0;
  }

  bool open(Head& h, const char* path, bool preload = true) {
    error = LoadError::None;
    if (h.loaded && !strcmp(h.path, path)) return true;
    h.loaded = h.prepared = false;
    h.path[0] = '\0';
    h.misses = 0;
    if (!h.reader.playRegionFile(path, preload)) {
      error = h.reader.getLoadError();
      return false;
    }
    h.loaded = true;
    snprintf(h.path, sizeof(h.path), "%s", path);
    return true;
  }

  bool prepare(Head& h, const char* path, int start, int length, float rate, bool bounce) {
    // Only the inactive reader calls the hook, and only between SD operations.
    // Scope it to preparation; normal reads and reloads never invoke it.
    struct ProgressScope {
      newdigate::ResamplingSdReader& reader;
      ProgressScope(newdigate::ResamplingSdReader& r, AudioRegionPlayer_F32* owner) : reader(r) {
        reader.setLoadProgress([](void* ctx) {
          static_cast<AudioRegionPlayer_F32*>(ctx)->refillActive();
        }, owner);
      }
      ~ProgressScope() { reader.setLoadProgress(nullptr, nullptr); }
    } progress(h.reader, this);
    refillActive();
    if (!open(h, path, false)) return false;
    const uint32_t frames = h.reader.getFileFrames();
    const uint32_t first = uint64_t(frames) * start / 1000;
    const uint32_t span = uint64_t(frames - first) * length / 1000;
    const uint32_t last = first + (span ? span : 1);
    h.reader.stop();
    if (!h.reader.setPlaybackRegion(first, last)) {
      error = LoadError::BadWav;
      return false;
    }
    h.reader.setPlaybackRate(rate);
    h.reader.setRegionFadeFrames(0);
    h.reader.retrigger();
    if (!h.reader.isPlaying() && h.reader.getPreloadError() == LoadError::FileIO) {
      // Retry an incomplete initial SD window while the old head is still
      // playing. The reader retains any blocks that loaded successfully.
      refillActive();
      h.reader.retrigger();
    }
    if (!h.reader.isPlaying()) {
      error = h.reader.getPreloadError();
      if (error == LoadError::None) error = LoadError::FileIO;
      return false;
    }
    h.start = start;
    h.length = length;
    h.rate = rate;
    h.bounce = bounce;
    h.loopCaptured = false;
    return true;
  }

  static void render(Head& h, float* left, float* right, unsigned count) {
    int16_t samples[8][AUDIO_BLOCK_SAMPLES];
    void* data[8];
    const int channels = h.reader.getNumChannels();
    if (channels < 1 || channels > 8) {
      h.active = false;
      return;
    }
    for (int ch = 0; ch < channels; ++ch) data[ch] = samples[ch];
    const unsigned n = h.reader.read(data, count);
    for (unsigned i = 0; i < n; ++i) {
      const float gain = h.gain.next() * (1.0f / 32768.0f);
      left[i] += samples[0][i] * gain;
      right[i] += samples[channels > 1 ? 1 : 0][i] * gain;
      if (h.retire && !h.gain.remaining && h.gain.value == 0.0f) {
        h.active = false;
        break;
      }
    }
    if (n < count || !h.reader.remainingRegionFrames(h.rate)) {
      h.reader.pauseRegion();
      h.active = false;
    }
  }
};
