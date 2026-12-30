/*
 * WavScan - CV-controlled sample regions
 * Based on the OneShot and WavPlay applets and TeensyVariablePlayback.
 *
 * SD card: /Samples/00/ through /Samples/99/; arbitrary 16-bit WAV filenames.
 * Start is relative to file length; length is relative to the remaining frames.
 * Start/length CV is sampled on each trigger or loop cycle.
 */

#include "../Audio/AudioRegionPlayer_F32.h"
#include <atomic>
#include <PlaybackCriticalSection.h>

class WavScanApplet : public HemisphereAudioAppletF32 {
public:
  const char* applet_name() { return "WavScan"; }

  void Start() {
    for (int ch = 0; ch < Channels(); ++ch) {
      PatchCableF32(InputF32(), ch, mixer[ch], 1);
      mixer[ch].gain(1, 1.0f);
      mixer[ch].gain(0, 1.0f);
      PatchCableF32(player, ch, mixer[ch], 0);
      PatchCableF32(mixer[ch], 0, OutputF32(), ch);
    }
    index_dirty = true;
  }

  void Unload() {
    request.store(REQ_NONE);
    file_cv_pending.store(false);
    file_sh_lag.store(0);
    deferred_request = REQ_NONE;
    held_file_cv.store(0.0f);
    file_selection_dirty.store(true);
    armed = false;
    ready = false;
    player.close();
    loaded_sample = -1;
    failed_sample = -1;
    index_dirty = true;
    starting = false;
    loaded_path[0] = '\0';
    scrolling = false;
    error_label = nullptr;
    ClearTimedLabel();
    AllowRestart();
  }

  void Reset() override {
    trigger_cv.Reset();
    reverse_cv.Reset();
    file_cv_pending.store(false);
    file_sh_lag.store(0);
    prev_gate = false;
  }

  void Controller() {
    const bool gate = trigger_cv.Gate();
    const bool trig = trigger_cv.Clock();
    if (trig) {
      const Request next = transport == TOGGLE && TransportActive() ? REQ_RELEASE : REQ_PLAY;
      if (file_sh && sample_cv.enabled()) {
        // Give a clocked CV source the same settling time as other Phazerville S&H applets.
        // Keep this countdown per audio applet, independent of the CV applet slots.
        file_sh_request.store(next);
        file_sh_lag.store(HEMISPHERE_ADC_LAG);
      } else {
        file_sh_lag.store(0);
        PublishTrigger(next);
      }
    } else {
      if (transport == GATE && prev_gate && !gate) {
        // Still capture the clocked CV, but don't start after the gate has fallen.
        file_sh_request.store(REQ_NONE);
        request.store(REQ_RELEASE);
      }
      if (file_sh_lag.load() && --file_sh_lag == 0)
        PublishTrigger(file_sh_request.load());
    }
    prev_gate = gate;
    if (reverse_cv.Clock()) reverse = !reverse;

    const float rate = pitch_cv
        ? PitchToRatio(pitch_offset * 128 + playrate_cv.In())
        : 0.01f * playrate + playrate_cv.InF(0.0f);
    rate_mod = constrain(rate * fine_ratio, 0.0f, 4.0f);
    if (ready) player.setPlaybackRate(SignedRate());

    float gain = dbToScalar(level) + level_cv.InF(0.0f);
    if (gain < 0.0f) gain = 0.0f;
    player.setEnvelopeGain(gain);
  }

  void mainloop() override {
    if (!SDcard_Ready) return;
    if (index_dirty) {
      ScanFolders();
      index_dirty = false;
      file_selection_dirty.store(true);
    }
    player.setLoopMode(loop_mode);
    // Consume the clocked voltage and its transport request together. The
    // control ISR must not publish a new trigger between these reads.
    Request req;
    bool captured = false;
    float captured_cv = 0.0f;
    // Keep the consumed request visible to the control ISR until handled.
    struct RequestScope {
      std::atomic<Request>& active;
      ~RequestScope() { active.store(REQ_NONE); }
    } scope{active_request};
    {
      newdigate::PlaybackCriticalSection lock;
      req = request.exchange(REQ_NONE);
      active_request.store(req);
      if (file_sh) {
        captured = file_cv_pending.exchange(false);
        captured_cv = held_file_cv.load();
      }
    }

    const bool manual_selection = file_selection_dirty.exchange(false);
    if (!file_sh) SelectSample(sample_cv.InF());
    else if (captured) SelectSample(captured_cv);
    else if (manual_selection) SelectSample(0.0f, false);

    if (req == REQ_STOP) {
      StopPlayback();
      return;
    }
    if (req == REQ_RELEASE) {
      deferred_request = REQ_NONE;
      if (armed && (release || fade_index)) {
        const unsigned ms = release ? EnvelopeMillis(release) : FadeMillis();
        player.releaseEnvelope(FadeFrames(ms));
      } else StopPlayback();
      return;
    }

    // Two readers can represent exactly two independent streams. While
    // both are audible, keep the latest trigger instead of cutting a head.
    if (player.transitioning()) {
      if (req == REQ_PLAY) deferred_request = req;
      return;
    }
    {
      newdigate::PlaybackCriticalSection lock;
      const Request deferred = deferred_request.exchange(REQ_NONE);
      if (req == REQ_NONE) req = deferred;
      active_request.store(req);
    }

    if (player.isReleasing() && req != REQ_PLAY) {
      if (player.releaseComplete() || (!player.isPlaying() && loop_mode == LoopMode::ONCE))
        StopPlayback();
      else if (!player.isPlaying()) StartRegion();
      else player.service(StartPosition(), RegionLength());
      return;
    }

    const int selected = sample_mod;
    const uint8_t bank = folder_mod;
    const bool selection_changed = loaded_folder != bank || loaded_sample != selected;
    if (failed_folder != bank || failed_sample != selected || manual_selection || captured)
      failed_sample = -1;

    if (!folder_files[bank]) {
      if (loaded_sample >= 0) {
        StopPlayback(true);
        ready = false;
        loaded_sample = -1;
        loaded_path[0] = '\0';
        scrolling = false;
      }
      error_label = "No File";
      if (req == REQ_PLAY) SetTimedLabel(error_label);
      return;
    }

    if (req == REQ_PLAY || (selection_changed && armed && failed_sample < 0)) {
      starting = true;
      StartSelected(bank, selected);
      starting = false;
    } else if ((selection_changed || !ready) && !armed && failed_sample < 0) {
      LoadSample(bank, selected);
    } else if (armed && !player.isPlaying()) {
      if (loop_mode == LoopMode::ONCE) StopPlayback();
      else StartRegion();
    }
    player.service(StartPosition(), RegionLength());
  }

  void View() {
    if (!SDcard_Ready) {
      gfxPrint(4, 25, "NO SD CARD!!");
      return;
    }

    const bool editing_file = EditMode() && (cursor == FOLDER || cursor == SAMPLE);
    const uint8_t shown_folder = editing_file ? folder : folder_mod;
    const uint16_t shown_sample = editing_file ? sample : sample_mod;
    gfxPrint(2, 13, "F");
    gfxStartCursor(11, 13);
    gfxPrintCompact(shown_folder, 2, true);
    gfxEndCursor(cursor == FOLDER, "Folder");
    if (folder_present[shown_folder]) gfxPixel(20, 18);

    gfxPrint(23, 13, "S");
    gfxStartCursor(32, 13);
    gfxPrintCompact(shown_sample, 2, true);
    gfxEndCursor(cursor == SAMPLE, SampleLabel());
    if (ready && loaded_folder == shown_folder && loaded_sample == shown_sample) gfxPixel(43, 18);
    if (folder_only) gfxFrame(0, 12, 9, 10, true);

    if (file_sh) gfxIcon(46, 13, LINK_ICON);
    if (cursor == FILE_SH) gfxCursor(46, 21, 8, "File S&H");
    gfxStartCursor(56, 13);
    gfxPrint(sample_cv);
    gfxEndCursor(cursor == SAMPLE_CV, true, sample_cv.InputName(), "FileCV");

    const bool playing = player.isPlaying();
    gfxIcon(1, 23, playing ? PLAY_ICON : STOP_ICON);

    if (playing) {
      const uint32_t ms = player.positionMillis();
      char counter[8];
      if (ms < 1000000) {
        snprintf(counter, sizeof(counter), "%03lu.%03lu",
                 (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
        gfxPos(19, 23);
      } else {
        // Longer files display minutes:seconds rather than freezing at 999.999.
        snprintf(counter, sizeof(counter), "%03lu:%02lu",
                 (unsigned long)min(ms / 60000, uint32_t(999)),
                 (unsigned long)(ms / 1000 % 60));
        gfxPos(21, 23);
      }
      gfxPrintCompact(counter);
      if (PlaybackReverse()) gfxInvert(18, 23, 28, 8);
    }

    gfxStartCursor(48, 23);
    gfxPrintIcon(PlaybackReverse() ? LEFT_ICON : RIGHT_ICON);
    gfxEndCursor(cursor == REVERSE, "Direction");
    gfxStartCursor(56, 23);
    gfxPrint(reverse_cv);
    if (!reverse_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 27);
    gfxEndCursor(cursor == REVERSE_CV, false, reverse_cv.InputName(), "DirTrig");

    gfxStartCursor(10, 23);
    gfxPrint(trigger_cv);
    if (!trigger_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 27);
    gfxEndCursor(cursor == TRIGGER_CV, false, trigger_cv.InputName(), "PlayTrig");

    const int start = StartPosition();
    const int length = RegionLength();

    gfxIcon(1, 33, START_ICON);
    gfxStartCursor(10, 33);
    gfxPrintRegionValue(cursor == START_POS && EditMode() ? start_pos : start);
    gfxEndCursor(cursor == START_POS, "Start");

    gfxIcon(33, 33, END_ICON);
    gfxStartCursor(44, 33);
    gfxPrintRegionValue(length);
    gfxEndCursor(cursor == LENGTH_POS, "Length");
    gfxStartCursor(56, 33);
    gfxPrint(length_cv);
    gfxEndCursor(cursor == LENGTH_CV, false, length_cv.InputName(), "Length CV");

    gfxStartCursor(22, 33);
    gfxPrint(start_cv);
    gfxEndCursor(cursor == START_CV, false, start_cv.InputName(), "Start CV");

    gfxIcon(1, 43, ATTACK_ICON);
    gfxStartCursor(12, 43);
    gfxPrintCompact(EnvelopeMillis(attack), 4);
    gfxEndCursor(cursor == ATTACK, "Attack ms");
    gfxIcon(33, 43, RELEASE_ICON);
    gfxStartCursor(44, 43);
    gfxPrintCompact(EnvelopeMillis(release), 4);
    gfxEndCursor(cursor == RELEASE, "Rel ms");

    // Keep the last secondary parameter visible while editing the main rows.
    switch (option_cursor) {
      case RATE:
      case RATE_CV:
      case FINE_TUNE:
        gfxIcon(1, 53, pitch_cv ? VOCT_ICON : GAUGE_ICON);
        gfxStartCursor(11, 53);
        if (pitch_cv) gfxPrintSignedCompact(pitch_offset);
        else gfxPrintCompact(playrate, 3);
        gfxEndCursor(cursor == RATE, true, nullptr, pitch_cv ? "V/Oct" : "Rate");
        gfxStartCursor(24, 53);
        gfxPrint(playrate_cv);
        gfxEndCursor(cursor == RATE_CV, false, playrate_cv.InputName(), pitch_cv ? "PitchCV" : "RateCV");

        gfxIcon(33, 53, PhzIcons::tuner);
        gfxStartCursor(44, 53);
        gfxPrintSignedCompact(fine_tune);
        gfxEndCursor(cursor == FINE_TUNE, "Tune ct");
        break;

      case LOOP_MODE:
      case TRIGGER_MODE:
        gfxIcon(1, 53, LOOP_ICON);
        gfxStartCursor(10, 53);
        gfxPrint(loop_mode == LoopMode::ONCE ? "One" : loop_mode == LoopMode::REPEAT ? "Rpt" : "P/P");
        gfxEndCursor(cursor == LOOP_MODE, "LoopMode");

        gfxIcon(33, 53, GATE_ICON);
        gfxStartCursor(42, 53);
        if (transport == TOGGLE) {
          gfxPrintIcon(PLAY_ICON);
          gfxPrint("/");
          gfxPrintIcon(STOP_ICON);
        } else gfxPrint(transport == GATE ? "Gtd" : "Trg");
        gfxEndCursor(cursor == TRIGGER_MODE, "Mode");
        break;

      case FADE:
      case LEVEL:
      case LEVEL_CV:
        gfxIcon(1, 53, XFADE_ICON);
        gfxStartCursor(10, 53);
        if (fade_index) gfxPrintCompact(FadeMillis(), 3);
        else gfxPrint("Off");
        gfxEndCursor(cursor == FADE, "XFade");

        gfxIcon(33, 53, PhzIcons::speaker);
        gfxStartCursor(43, 53);
        gfxPrintSignedCompact(level);
        gfxEndCursor(cursor == LEVEL, "Level dB");
        gfxStartCursor(56, 53);
        gfxPrint(level_cv);
        gfxEndCursor(cursor == LEVEL_CV, false, level_cv.InputName(), "Gain CV");
        break;
    }
    gfxDisplayInputMapEditor();
  }

  void AuxButton() {
    if (EditMode() && cursor == SAMPLE_CV) {
      folder_only = !folder_only;
      SetTimedLabel(folder_only ? "ConFldr" : "ConNone");
    } else if (EditMode() && cursor == RATE) {
      pitch_cv = !pitch_cv;
    } else {
      newdigate::PlaybackCriticalSection lock;
      const Request next = TransportActive() ? REQ_RELEASE : REQ_PLAY;
      file_sh_lag.store(0);
      request.store(next);
    }
  }

  void OnButtonPress() {
    if (CheckEditInputMapPress(cursor,
        IndexedInput(SAMPLE_CV, sample_cv),
        IndexedInput(RATE_CV, playrate_cv),
        IndexedInput(LEVEL_CV, level_cv),
        IndexedInput(TRIGGER_CV, trigger_cv),
        IndexedInput(START_CV, start_cv),
        IndexedInput(LENGTH_CV, length_cv),
        IndexedInput(REVERSE_CV, reverse_cv))) return;

    if (cursor == FILE_SH) {
      file_sh = !file_sh;
      file_cv_pending.store(false);
      file_sh_lag.store(0);
      SetTimedLabel(file_sh ? "File S&H" : "File Live");
    } else if (cursor == REVERSE) {
      reverse = !reverse;
      SetTimedLabel(reverse ? "Reverse" : "Forward");
    } else {
      CursorToggle();
      if (cursor == SAMPLE && EditMode() && error_label) SetTimedLabel(error_label);
    }
  }

  void OnEncoderMove(int direction) {
    if (!EditMode()) {
      MoveCursor(cursor, direction, NUM_PARAMS - 1);
      if (cursor == SAMPLE && !folder_files[folder])
        MoveCursor(cursor, direction, NUM_PARAMS - 1);
      if (cursor >= RATE) option_cursor = cursor;
      return;
    }
    ClearTimedLabel();
    if (EditSelectedInputMap(direction)) return;
    switch (cursor) {
      case FOLDER:
        folder = constrain(folder + direction, 0, FOLDER_COUNT - 1);
        sample = min(int(sample), max(0, int(folder_files[folder]) - 1));
        file_selection_dirty.store(true);
        break;
      case SAMPLE:
        sample = constrain(int(sample) + direction, 0, max(0, int(folder_files[folder]) - 1));
        file_selection_dirty.store(true);
        break;
      case SAMPLE_CV: sample_cv.ChangeSource(direction); break;
      case RATE:
        if (pitch_cv) pitch_offset = constrain(pitch_offset + direction, -48, 24);
        else playrate = constrain(int(playrate) + direction, 0, 400);
        break;
      case RATE_CV: playrate_cv.ChangeSource(direction); break;
      case FINE_TUNE: SetFineTune(fine_tune + direction); break;
      case LEVEL: level = constrain(level + direction, LVL_MIN_DB, 12); break;
      case FADE:
        fade_index = constrain(int(fade_index) + direction, 0, FADE_MAX_INDEX);
        player.setRegionFadeFrames(FadeFrames(FadeMillis()));
        break;
      case LEVEL_CV: level_cv.ChangeSource(direction); break;
      case TRIGGER_CV: trigger_cv.ChangeSource(direction); break;
      case TRIGGER_MODE: transport = constrain(transport + direction, 0, 2); break;
      case LOOP_MODE: loop_mode = constrain(loop_mode + direction, 0, int(LoopMode::PINGPONG)); break;
      case ATTACK: attack = constrain(int(attack) + direction, 0, ENV_MAX_INDEX); break;
      case RELEASE: release = constrain(int(release) + direction, 0, ENV_MAX_INDEX); break;
      case START_POS: start_pos = constrain((int(start_pos) / 10 + direction) * 10, 0, 990); break;
      case START_CV: start_cv.ChangeSource(direction); break;
      case LENGTH_POS: length_pos = constrain((int(length_pos) / 10 + direction) * 10, 10, 1000); break;
      case LENGTH_CV: length_cv.ChangeSource(direction); break;
      case REVERSE_CV: reverse_cv.ChangeSource(direction); break;
      default: break;
    }
  }

  void OnDataRequest(std::array<uint64_t, CONFIG_SIZE>& data) override {
    request.store(REQ_NONE);
    file_cv_pending.store(false);
    file_sh_lag.store(0);
    StopPlayback();
    data[0] = PackPackables(folder, pack<8>(sample), fine_tune, sample_cv, pack<9>(playrate), pack<7>(pitch_offset), level);
    data[1] = PackPackables(playrate_cv, level_cv, trigger_cv);
    data[2] = PackPackables(start_pos, length_pos, start_cv, length_cv);
    data[3] = PackPackables(reverse_cv, pack<2>(transport), pack<2>(loop_mode),
                            pack<1>(folder_only), pack<1>(pitch_cv),
                            pack<1>(reverse), attack, release, pack<1>(file_sh), pack<4>(fade_index));
  }

  void OnDataReceive(const std::array<uint64_t, CONFIG_SIZE>& data) override {
    UnpackPackables(data[0], folder, pack<8>(sample), fine_tune, sample_cv, pack<9>(playrate), pack<7>(pitch_offset), level);
    UnpackPackables(data[1], playrate_cv, level_cv, trigger_cv);
    UnpackPackables(data[2], start_pos, length_pos, start_cv, length_cv);
    UnpackPackables(data[3], reverse_cv, pack<2>(transport), pack<2>(loop_mode),
                            pack<1>(folder_only), pack<1>(pitch_cv),
                            pack<1>(reverse), attack, release, pack<1>(file_sh), pack<4>(fade_index));
    folder = constrain(int(folder), 0, FOLDER_COUNT - 1);
    sample = min(sample, uint16_t(FILES_PER_FOLDER - 1));
    held_file_cv.store(0.0f);
    file_selection_dirty.store(true);
    file_cv_pending.store(false);
    file_sh_lag.store(0);
    transport = constrain(int(transport), 0, 2);
    loop_mode = constrain(int(loop_mode), 0, int(LoopMode::PINGPONG));
    playrate = min(playrate, uint16_t(400));
    pitch_offset = constrain(int(pitch_offset), -48, 24);
    SetFineTune(fine_tune);
    level = constrain(int(level), LVL_MIN_DB, 12);
    start_pos = min(start_pos, uint16_t(999));
    length_pos = constrain(int(length_pos), 1, 1000);
    attack = min(attack, uint8_t(ENV_MAX_INDEX));
    release = min(release, uint8_t(ENV_MAX_INDEX));
    fade_index = min(fade_index, uint8_t(FADE_MAX_INDEX));
    deferred_request = REQ_NONE;
    request.store(REQ_STOP);
  }

protected:
  void SetHelp() override {}

private:
  enum Cursor {
    FOLDER, SAMPLE, FILE_SH, SAMPLE_CV, TRIGGER_CV, REVERSE, REVERSE_CV,
    START_POS, START_CV, LENGTH_POS, LENGTH_CV, ATTACK, RELEASE,
    RATE, RATE_CV, FINE_TUNE, LOOP_MODE, TRIGGER_MODE, FADE, LEVEL, LEVEL_CV, NUM_PARAMS
  };
  enum { RETRIG, GATE, TOGGLE };
  using LoopMode = AudioRegionPlayer_F32::LoopMode;
  enum Request : uint8_t { REQ_NONE, REQ_PLAY, REQ_RELEASE, REQ_STOP };

  static constexpr int FOLDER_COUNT = 100, FILES_PER_FOLDER = 100;
  static constexpr int ENV_MAX_INDEX = 189;
  static constexpr int FADE_MAX_INDEX = 10;

  int cursor = 0;
  int option_cursor = RATE;
  uint8_t folder = 0, folder_mod = 0;
  uint16_t sample = 0, sample_mod = 0;
  uint16_t playrate = 100, start_pos = 0, length_pos = 1000; // tenths of percent for region
  int8_t pitch_offset = 0, fine_tune = 0, level = -3;
  uint8_t transport = RETRIG, loop_mode = LoopMode::ONCE;
  bool folder_only = false, file_sh = false, pitch_cv = false, reverse = false;
  uint8_t fade_index = 0; // Off by default.
  uint8_t attack = 0, release = 5; // Indices into EnvelopeMillis().
  CVInputMap sample_cv, playrate_cv, level_cv, start_cv, length_cv;
  DigitalInputMap trigger_cv, reverse_cv;

  AudioRegionPlayer_F32 player;
  AudioMixer4_F32 mixer[2];

  std::atomic<Request> request{REQ_NONE};
  std::atomic<Request> active_request{REQ_NONE};
  std::atomic<float> held_file_cv{0.0f};
  std::atomic<bool> file_selection_dirty{true};
  std::atomic<bool> file_cv_pending{false};
  std::atomic<uint8_t> file_sh_lag{0};
  std::atomic<Request> file_sh_request{REQ_NONE};
  std::atomic<Request> deferred_request{REQ_NONE};
  volatile float rate_mod = 1.0f, fine_ratio = 1.0f;
  bool prev_gate = false;
  volatile bool armed = false, starting = false;
  bool ready = false, index_dirty = true;
  uint8_t folder_files[FOLDER_COUNT] = {};
  bool folder_present[FOLDER_COUNT] = {};
  int total_files = 0;
  int loaded_sample = -1;
  uint8_t loaded_folder = 0;
  int failed_sample = -1;
  uint8_t failed_folder = 0;
  char loaded_path[280] = {}, name_label[9] = {};
  const char* error_label = nullptr;
  bool scrolling = false;
  uint32_t scroll_start = 0;

  void PublishTrigger(Request next) {
    // File S&H clocks independently of transport, including a toggle to stop.
    if (file_sh) {
      held_file_cv.store(sample_cv.InF());
      file_cv_pending.store(true);
    }
    if (next != REQ_NONE) request.store(next);
  }

  bool TransportActive() {
    if (file_sh_lag.load()) {
      const Request delayed = file_sh_request.load();
      if (delayed != REQ_NONE) return delayed == REQ_PLAY;
    }
    const Request pending = request.load();
    if (pending != REQ_NONE) return pending == REQ_PLAY;
    const Request active = active_request.load();
    if (active != REQ_NONE) return active == REQ_PLAY;
    return deferred_request.load() == REQ_PLAY ||
           ((armed || starting) && !player.isReleasing());
  }

  void StopPlayback(bool close_file = false) {
    deferred_request = REQ_NONE;
    armed = false;
    if (close_file) player.close();
    else player.stop();
  }

  void SelectSample(float cv, bool apply_cv = true) {
    const int count = folder_files[folder];
    sample = constrain(int(sample), 0, max(0, count - 1));
    folder_mod = folder;
    sample_mod = sample;
    if (!apply_cv || !sample_cv.enabled()) return;
    if (folder_only) {
      sample_mod = constrain(int(sample) + int(cv * count), 0, max(0, count - 1));
    } else if (total_files) {
      int index = sample;
      for (int bank = 0; bank < folder; ++bank) index += folder_files[bank];
      // Retain relative CV selection, scaled to the complete file list.
      index = constrain(index + int(cv * total_files), 0, total_files - 1);
      for (int bank = 0; bank < FOLDER_COUNT; ++bank) {
        if (index < folder_files[bank]) {
          folder_mod = bank;
          sample_mod = index;
          break;
        }
        index -= folder_files[bank];
      }
    }
  }

  bool PlaybackReverse() {
    return player.isPlaying() ? player.playbackReverse() : reverse;
  }

  float SignedRate() {
    return reverse ? -rate_mod : rate_mod;
  }

  int StartPosition() {
    return constrain(int(start_pos) + start_cv.InRescaled(1000), 0, 999);
  }

  int RegionLength() {
    return constrain(int(length_pos) + length_cv.InRescaled(1000), 1, 1000);
  }

  static unsigned EnvelopeMillis(uint8_t index) {
    index = min(index, uint8_t(ENV_MAX_INDEX));
    return index < 100 ? unsigned(index) * 10 : 1000 + unsigned(index - 100) * 100;
  }

  void gfxPrintCompact(const char* text) {
    int x = gfxGetPrintPosX();
    const int y = gfxGetPrintPosY();
    for (; *text; ++text) {
      if (*text == '.' || *text == ':') {
        gfxPixel(x, y + 6);
        if (*text == ':') gfxPixel(x, y + 2);
        x += 2;
      } else {
        if (*text >= '0' && *text <= '9')
          gfxBitmap(x, y, 3, COMPACT_DIGITS[*text - '0']);
        else if (*text == '+' || *text == '-')
          gfxBitmap(x, y, 3, COMPACT_SIGNS[*text == '-']);
        x += 4;
      }
    }
    gfxPos(x, y);
  }

  void gfxPrintCompact(unsigned value, int width, bool zero_pad = false) {
    char buf[6];
    snprintf(buf, sizeof(buf), zero_pad ? "%0*u" : "%*u", width, value);
    gfxPrintCompact(buf);
  }

  void gfxPrintSignedCompact(int value) {
    char buf[5];
    snprintf(buf, sizeof(buf), value ? "%+3d" : "%3d", value);
    gfxPrintCompact(buf);
  }

  void SetFineTune(int cents) {
    fine_tune = constrain(cents, -50, 50);
    fine_ratio = SemitonesToRatio(0.01f * fine_tune);
  }

  void gfxPrintRegionValue(int value) {
    gfxPrintCompact(constrain((value + 5) / 10, 0, 100), 3);
  }

  unsigned FadeMillis() const {
    static constexpr uint8_t times[] = {0, 1, 2, 5, 10, 20, 50, 100, 150, 200, 250};
    return times[fade_index];
  }

  static uint32_t FadeFrames(unsigned ms) {
    return uint32_t(ms * AUDIO_SAMPLE_RATE_EXACT / 1000.0f + 0.5f);
  }

  void StartRegion() {
    if (!ready) return;
    const int start = StartPosition(), length = RegionLength();
    if (player.startRegion(loaded_path, start, length, SignedRate(),
                           FadeFrames(FadeMillis()), loop_mode, 0, false)) {
      armed = true;
    } else {
      ReportError(player.getLoadError());
      StopPlayback();
    }
  }

  void ReportError(newdigate::PlaybackLoadError err) {
    error_label = newdigate::playbackLoadErrorLabel(err);
    if (error_label) SetTimedLabel(error_label);
  }

  static bool IsWav(const char* name) {
    if (!name || name[0] == '.') return false;
    const size_t len = strlen(name);
    return len > 4 && strcasecmp(name + len - 4, ".wav") == 0;
  }

  void ScanFolders() {
    total_files = 0;
    for (int bank = 0; bank < FOLDER_COUNT; ++bank) {
      folder_files[bank] = 0;
      folder_present[bank] = false;
    }
    File root = SD.open("/Samples/");
    if (!root) return;
    while (File dir = root.openNextFile()) {
      const char* name = dir.name();
      if (dir.isDirectory() && name && strlen(name) == 2 &&
          name[0] >= '0' && name[0] <= '9' && name[1] >= '0' && name[1] <= '9') {
        const int bank = (name[0] - '0') * 10 + name[1] - '0';
        folder_present[bank] = true;
        while (folder_files[bank] < FILES_PER_FOLDER) {
          File entry = dir.openNextFile();
          if (!entry) break;
          if (!entry.isDirectory() && IsWav(entry.name())) ++folder_files[bank];
          entry.close();
        }
        total_files += folder_files[bank];
      }
      dir.close();
    }
    root.close();
  }

  bool FindSample(uint8_t bank, int index, char* filename, size_t size) {
    char path[24];
    snprintf(path, sizeof(path), "/Samples/%02u/", bank);
    newdigate::AudioEventResponder::disableResponse();
    player.refillActive();
    File dir = SD.open(path);
    if (!dir) {
      newdigate::AudioEventResponder::enableResponse();
      return false;
    }
    bool found = false;
    int i = 0;
    while (true) {
      File entry = dir.openNextFile();
      if (!entry) break;
      const char* name = entry.name();
      if (!entry.isDirectory() && IsWav(name) && i++ == index) {
        const int result = snprintf(filename, size, "%s%s", path, name);
        found = result >= 0 && size_t(result) < size;
        entry.close();
        break;
      }
      entry.close();
      player.refillActive();
    }
    dir.close();
    player.refillActive();
    newdigate::AudioEventResponder::enableResponse();
    return found;
  }

  void SetLoaded(uint8_t bank, int index, const char* filename) {
    loaded_folder = bank;
    loaded_sample = index;
    snprintf(loaded_path, sizeof(loaded_path), "%s", filename);
    scrolling = false;
    ready = true;
    failed_sample = -1;
    error_label = nullptr;
  }

  void LoadFailed(uint8_t bank, int index, newdigate::PlaybackLoadError err) {
    failed_folder = bank;
    failed_sample = index;
    ReportError(err);
  }

  void LoadSample(uint8_t bank, int index) {
    char filename[280];
    if (!FindSample(bank, index, filename, sizeof(filename))) {
      LoadFailed(bank, index, newdigate::PlaybackLoadError::NoFile);
      return;
    }
    if (!player.load(filename)) {
      ready = false;
      LoadFailed(bank, index, player.getLoadError());
      return;
    }
    SetLoaded(bank, index, filename);
  }

  void StartSelected(uint8_t bank, int index) {
    char filename[280];
    if (ready && loaded_folder == bank && loaded_sample == index)
      snprintf(filename, sizeof(filename), "%s", loaded_path);
    else if (!FindSample(bank, index, filename, sizeof(filename))) {
      LoadFailed(bank, index, newdigate::PlaybackLoadError::NoFile);
      return;
    }
    const int start = StartPosition(), length = RegionLength();
    if (!player.startRegion(filename, start, length, SignedRate(),
                            FadeFrames(FadeMillis()), loop_mode,
                            FadeFrames(EnvelopeMillis(attack)), true)) {
      // A natural seam may have started since the mainloop checked.
      if (player.getLoadError() == newdigate::PlaybackLoadError::None)
        deferred_request = REQ_PLAY;
      else
        LoadFailed(bank, index, player.getLoadError());
      return;
    }
    SetLoaded(bank, index, filename);
    armed = true;
  }

  const char* SampleLabel() {
    if (cursor != SAMPLE || !EditMode()) {
      scrolling = false;
      return "Sample";
    }
    if (!ready || loaded_folder != folder || loaded_sample != sample || !loaded_path[0]) {
      scrolling = false;
      return nullptr;
    }
    if (!scrolling) {
      scroll_start = millis();
      scrolling = true;
    }
    const char* name = strrchr(loaded_path, '/') + 1;
    const size_t len = min(size_t(255), strlen(name) - 4);
    size_t offset = 0;
    if (len > 8) {
      const size_t last = len - 8;
      const uint32_t t = (millis() - scroll_start) % (1600 + 250 * last);
      if (t >= 800) offset = min(last, size_t(1 + (t - 800) / 250));
    }
    snprintf(name_label, sizeof(name_label), "%.*s", int(min(size_t(8), len - offset)), name + offset);
    return name_label;
  }
};
