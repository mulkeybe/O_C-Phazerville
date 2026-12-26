/*
 * WavScan - CV-controlled sample regions
 * Based on the OneShot and WavPlay applets and TeensyVariablePlayback.
 *
 * SD card: /Samples/00/ through /Samples/09/; arbitrary 16-bit WAV filenames.
 * Regions are relative to file length; no BPM metadata is required.
 * Start/length CV is sampled on each trigger or loop cycle.
 */

#include <TeensyVariablePlayback.h>
#include <atomic>

class WavScanApplet : public HemisphereAudioAppletF32 {
public:
  const char* applet_name() { return "WavScan"; }

  void Start() {
    for (int ch = 0; ch < Channels(); ++ch) {
      PatchCableF32(InputF32(), ch, mixer[ch], 1);
      mixer[ch].gain(1, 1.0f);
      mixer[ch].gain(0, 0.0f);
      PatchCable(player, ch, converter, ch);
      PatchCableF32(converter, ch, mixer[ch], 0);
      PatchCableF32(mixer[ch], 0, OutputF32(), ch);
    }
    if (SDcard_Ready) {
      player.enableInterpolation(true);
      player.setBufferInPSRAM(false);
    }
    index_dirty = true;
  }

  void Unload() {
    request.store(REQ_NONE);
    file_cv_lag = 0;
    held_file_cv.store(0.0f);
    file_selection_dirty.store(true);
    armed = false;
    ready = false;
    player.close();
    loaded_sample = -1;
    index_dirty = true;
    env_stage = ENV_IDLE;
    env_level = 0.0f;
    starting = false;
    loaded_name[0] = '\0';
    scrolling = false;
    error_label = nullptr;
    ClearTimedLabel();
    AllowRestart();
  }

  void Reset() override {
    trigger_cv.Reset();
    reverse_cv.Reset();
    file_cv_lag = 0;
    prev_gate = false;
  }

  void Controller() {
    const bool gate = trigger_cv.Gate();
    const bool trig = trigger_cv.Clock();
    if (trig) {
      if (transport == TOGGLE && TransportActive()) {
        file_cv_lag = 0;
        request.store(REQ_RELEASE);
      } else if (file_sh && sample_cv.enabled()) {
        // The digital edge can precede the settled ADC value. Use a
        // per-instance countdown, as in the Karplus-Strong audio applet.
        file_cv_lag = HEMISPHERE_ADC_LAG;
      } else {
        Trigger();
      }
    } else if (transport == GATE && prev_gate && !gate) {
      file_cv_lag = 0;
      request.store(REQ_RELEASE);
    }
    if (file_cv_lag && --file_cv_lag == 0) Trigger();
    prev_gate = gate;
    if (reverse_cv.Clock()) reverse = !reverse;

    float rate = 0.01f * playrate;
    if (pitch_cv) rate *= PitchToRatio(playrate_cv.In());
    else rate += playrate_cv.InF(0.0f);
    rate_mod = constrain(rate, 0.0f, 4.0f);
    if (ready) player.setPlaybackRate(SignedRate());

    UpdateEnvelope();
    float gain = dbToScalar(level) + level_cv.InF(0.0f);
    if (gain < 0.0f) gain = 0.0f;
    for (int ch = 0; ch < Channels(); ++ch) mixer[ch].gain(0, gain * env_level);
  }

  void mainloop() override {
    if (!SDcard_Ready) return;
    if (index_dirty) {
      ScanFolders();
      index_dirty = false;
      file_selection_dirty.store(true);
    }
    const Request req = request.exchange(REQ_NONE);
    const bool manual_selection = file_selection_dirty.exchange(false);
    // Like WavPlay, hold the selected file, not a continuously applied CV offset.
    if (!file_sh || req == REQ_PLAY) SelectSample();
    else if (manual_selection) SelectSample(false);
    if (req == REQ_STOP) StopPlayback();
    if (req == REQ_RELEASE) BeginRelease();
    if (request.load() == REQ_STOP && req != REQ_PLAY) return;

    // Do not change files underneath a release fade.
    if (env_stage == ENV_RELEASE && req != REQ_PLAY) {
      if (armed && !player.isPlaying()) {
        if (loop_mode == ONCE) StopPlayback();
        else if (request.load() == REQ_NONE) StartRegion(loop_mode == PINGPONG);
      }
      return;
    }

    const int selected = sample_mod;
    const uint8_t bank = folder_mod;
    const bool selection_changed = loaded_folder != bank || loaded_sample != selected;
    const bool has_file = folder_files[bank] != 0;
    if (!has_file) {
      if (loaded_sample >= 0) {
        StopPlayback();
        ready = false;
        player.close();
        loaded_sample = -1;
        loaded_name[0] = '\0';
        scrolling = false;
      }
      error_label = "No File";
      if (req == REQ_PLAY) SetTimedLabel(error_label);
      return;
    }

    if (req == REQ_PLAY) {
      starting = true;
      env_stage = ENV_IDLE;
      env_level = 0.0f;
      for (int ch = 0; ch < Channels(); ++ch) mixer[ch].gain(0, 0.0f);
      if (selection_changed || !ready) LoadSample(bank, selected);
      if (ready && request.load() != REQ_STOP) {
        StartRegion(false);
        if (armed) BeginAttack();
      }
      starting = false;
    } else if (selection_changed) {
      const bool was_playing = armed && (player.isPlaying() || loop_mode != ONCE);
      LoadSample(bank, selected);
      if (was_playing && ready && request.load() == REQ_NONE) StartRegion(false);
      if (!armed) {
        env_stage = ENV_IDLE;
        env_level = 0.0f;
      }
    } else if (req != REQ_STOP && armed && !player.isPlaying()) {
      if (loop_mode == ONCE) StopPlayback();
      else if (request.load() == REQ_NONE) StartRegion(loop_mode == PINGPONG);
    }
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
    graphics.printf("%u", shown_folder);
    gfxEndCursor(cursor == FOLDER, "Folder");
    if (folder_present[shown_folder]) gfxPixel(18, 18);

    gfxPrint(23, 13, "S");
    gfxStartCursor(32, 13);
    graphics.printf("%02u", shown_sample);
    gfxEndCursor(cursor == SAMPLE, SampleLabel());
    if (ready && loaded_folder == shown_folder && loaded_sample == shown_sample) gfxPixel(44, 18);
    if (folder_only) gfxFrame(0, 12, 9, 10, true);

    if (file_sh) gfxIcon(46, 13, LINK_ICON);
    if (cursor == FILE_SH) gfxFrame(45, 12, 10, 10, true);
    gfxStartCursor(56, 13);
    gfxPrint(sample_cv);
    gfxEndCursor(cursor == SAMPLE_CV, true, sample_cv.InputName(), "FileCV");

    const bool playing = player.isPlaying();
    gfxIcon(9, 23, playing ? PLAY_ICON : STOP_ICON);

    if (playing) {
      const uint32_t ms = player.positionMillis();
      char counter[16];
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
      PrintCompact(counter);
    }

    gfxStartCursor(48, 23);
    gfxPrintIcon(PlaybackReverse() ? LEFT_ICON : RIGHT_ICON);
    gfxEndCursor(cursor == REVERSE, "Direction");
    gfxStartCursor(56, 23);
    gfxPrint(reverse_cv);
    if (!reverse_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 27);
    gfxEndCursor(cursor == REVERSE_CV, false, reverse_cv.InputName(), "DirTrig");

    gfxStartCursor(0, 23);
    gfxPrint(trigger_cv);
    if (!trigger_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 27);
    gfxEndCursor(cursor == TRIGGER_CV, false, trigger_cv.InputName(), "PlayTrig");

    const int start = StartPosition();
    const int length = RegionLength(start);

    gfxIcon(9, 33, START_ICON);
    gfxStartCursor(19, 33);
    PrintRegionValue(cursor == START_POS && EditMode() ? start_pos : start);
    gfxEndCursor(cursor == START_POS, "Start");

    gfxIcon(34, 33, LENGTH_ICON);
    gfxStartCursor(44, 33);
    PrintRegionValue(cursor == LENGTH_POS && EditMode() ? length_pos : length);
    gfxEndCursor(cursor == LENGTH_POS, "Length");
    gfxStartCursor(56, 33);
    gfxPrint(length_cv);
    gfxEndCursor(cursor == LENGTH_CV, false, length_cv.InputName(), "Length CV");

    gfxStartCursor(0, 33);
    gfxPrint(start_cv);
    gfxEndCursor(cursor == START_CV, false, start_cv.InputName(), "Start CV");

    gfxIcon(1, 43, ATTACK_ICON);
    gfxStartCursor(12, 43);
    PrintEnvelopeValue(attack);
    gfxEndCursor(cursor == ATTACK, "Attack ms");
    gfxIcon(33, 43, RELEASE_ICON);
    gfxStartCursor(44, 43);
    PrintEnvelopeValue(release);
    gfxEndCursor(cursor == RELEASE, "Rel ms");

    // Keep the last secondary parameter visible while editing the main rows.
    switch (option_cursor) {
      case RATE:
      case RATE_CV:
        gfxPrint(1, 53, pitch_cv ? "Pitch" : "Rate");
        gfxStartCursor(32, 53);
        graphics.printf("%3u%%", playrate);
        gfxEndCursor(cursor == RATE, true, nullptr, "PlayRate");
        gfxStartCursor(56, 53);
        gfxPrint(playrate_cv);
        gfxEndCursor(cursor == RATE_CV, false, playrate_cv.InputName(), "Rate CV");
        break;
      case LEVEL:
      case LEVEL_CV:
        gfxPrint(1, 53, "Lvl");
        gfxStartCursor(28, 53);
        graphics.printf("%3d", level);
        gfxEndCursor(cursor == LEVEL, "Level dB");
        gfxStartCursor(56, 53);
        gfxPrint(level_cv);
        gfxEndCursor(cursor == LEVEL_CV, false, level_cv.InputName(), "Gain CV");
        break;
      case TRIGGER_MODE:
      case LOOP_MODE:
        gfxIcon(1, 53, GATE_ICON);
        gfxStartCursor(10, 53);
        if (transport == TOGGLE) {
          gfxPrintIcon(PLAY_ICON);
          gfxPrint("/");
          gfxPrintIcon(STOP_ICON);
        } else gfxPrint(transport == GATE ? "Gtd" : "Trg");
        gfxEndCursor(cursor == TRIGGER_MODE, "Mode");

        gfxIcon(35, 53, LOOP_ICON);
        gfxStartCursor(44, 53);
        gfxPrint(loop_mode == ONCE ? "One" : loop_mode == REPEAT ? "Rpt" : "P/P");
        gfxEndCursor(cursor == LOOP_MODE, "LoopMode");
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
    } else if (TransportActive()) {
      file_cv_lag = 0;
      request.store(REQ_RELEASE);
    } else {
      Trigger();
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
      SetTimedLabel(file_sh ? "File S&H" : "File Live");
    } else if (cursor == REVERSE) {
      reverse = !reverse;
      SetTimedLabel(PlaybackReverse() ? "Reverse" : "Forward");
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
      case RATE: playrate = constrain(int(playrate) + direction, 0, 400); break;
      case RATE_CV: playrate_cv.ChangeSource(direction); break;
      case LEVEL: level = constrain(level + direction, -90, 12); break;
      case LEVEL_CV: level_cv.ChangeSource(direction); break;
      case TRIGGER_CV: trigger_cv.ChangeSource(direction); break;
      case TRIGGER_MODE: transport = constrain(transport + direction, 0, 2); break;
      case LOOP_MODE: loop_mode = constrain(loop_mode + direction, 0, 2); break;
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
    file_cv_lag = 0;
    StopPlayback();
    data[0] = PackPackables(folder, sample, sample_cv, playrate, level);
    data[1] = PackPackables(playrate_cv, level_cv, trigger_cv);
    data[2] = PackPackables(start_pos, length_pos, start_cv, length_cv);
    data[3] = PackPackables(reverse_cv, pack<2>(transport), pack<2>(loop_mode),
                            pack<1>(folder_only), pack<1>(pitch_cv),
                            pack<1>(reverse), attack, release, pack<1>(file_sh));
  }

  void OnDataReceive(const std::array<uint64_t, CONFIG_SIZE>& data) override {
    UnpackPackables(data[0], folder, sample, sample_cv, playrate, level);
    UnpackPackables(data[1], playrate_cv, level_cv, trigger_cv);
    UnpackPackables(data[2], start_pos, length_pos, start_cv, length_cv);
    UnpackPackables(data[3], reverse_cv, pack<2>(transport), pack<2>(loop_mode),
                            pack<1>(folder_only), pack<1>(pitch_cv),
                            pack<1>(reverse), attack, release, pack<1>(file_sh));
    folder = constrain(int(folder), 0, FOLDER_COUNT - 1);
    sample = min(sample, uint16_t(FILES_PER_FOLDER - 1));
    held_file_cv.store(0.0f);
    file_selection_dirty.store(true);
    file_cv_lag = 0;
    transport = constrain(int(transport), 0, 2);
    loop_mode = constrain(int(loop_mode), 0, 2);
    playrate = min(playrate, uint16_t(400));
    level = constrain(int(level), -90, 12);
    start_pos = min(start_pos, uint16_t(999));
    length_pos = constrain(int(length_pos), 1, 1000);
    attack = min(attack, uint8_t(ENV_MAX_INDEX));
    release = min(release, uint8_t(ENV_MAX_INDEX));
    request.store(REQ_STOP);
  }

protected:
  void SetHelp() override {}

private:
  enum Cursor {
    FOLDER, SAMPLE, FILE_SH, SAMPLE_CV, TRIGGER_CV, REVERSE, REVERSE_CV,
    START_CV, START_POS, LENGTH_POS, LENGTH_CV, ATTACK, RELEASE,
    RATE, RATE_CV, TRIGGER_MODE, LOOP_MODE, LEVEL, LEVEL_CV, NUM_PARAMS
  };
  enum { RETRIG, GATE, TOGGLE };
  enum { ONCE, REPEAT, PINGPONG };
  enum Request : uint8_t { REQ_NONE, REQ_PLAY, REQ_RELEASE, REQ_STOP };
  enum EnvelopeStage : uint8_t { ENV_IDLE, ENV_ATTACK, ENV_SUSTAIN, ENV_RELEASE };

  static constexpr int FOLDER_COUNT = 10, FILES_PER_FOLDER = 100;
  static constexpr int ENV_MAX_INDEX = 189;

  int cursor = 0;
  int option_cursor = RATE;
  uint8_t folder = 0, folder_mod = 0;
  uint16_t sample = 0, sample_mod = 0;
  uint16_t playrate = 100, start_pos = 0, length_pos = 1000; // tenths of percent for region
  int8_t level = -3;
  uint8_t transport = RETRIG, loop_mode = ONCE;
  bool folder_only = false, file_sh = false, pitch_cv = false, reverse = false;
  uint8_t attack = 0, release = 5; // Indices into EnvelopeMillis().
  CVInputMap sample_cv, playrate_cv, level_cv, start_cv, length_cv;
  DigitalInputMap trigger_cv, reverse_cv;

  AudioPlaySdResmp player;
  AudioConvertI16toF32Multi<STEREO> converter;
  AudioMixer4_F32 mixer[2];

  std::atomic<Request> request{REQ_NONE};
  std::atomic<float> held_file_cv{0.0f};
  std::atomic<bool> file_selection_dirty{true};
  volatile uint8_t file_cv_lag = 0;
  volatile float rate_mod = 1.0f;
  bool prev_gate = false, pingpong_reverse = false;
  volatile bool armed = false, starting = false;
  bool ready = false, index_dirty = true;
  uint16_t folder_files[FOLDER_COUNT] = {};
  bool folder_present[FOLDER_COUNT] = {};
  int total_files = 0;
  volatile EnvelopeStage env_stage = ENV_IDLE;
  volatile float env_level = 0.0f;
  int loaded_sample = -1;
  uint8_t loaded_folder = 0;
  const char* error_label = nullptr;
  char loaded_name[256] = {}, name_label[9] = {};
  bool scrolling = false;
  uint32_t scroll_start = 0;

  bool TransportActive() {
    const Request pending = request.load();
    return file_cv_lag || pending == REQ_PLAY ||
           (pending == REQ_NONE && (armed || starting) && env_stage != ENV_RELEASE);
  }

  void Trigger() {
    file_cv_lag = 0;
    if (file_sh) held_file_cv.store(sample_cv.InF());
    request.store(REQ_PLAY);
  }

  void BeginAttack() {
    env_level = attack ? 0.0f : 1.0f;
    env_stage = attack ? ENV_ATTACK : ENV_SUSTAIN;
  }

  void BeginRelease() {
    if (!armed || !release || env_level <= 0.0f) StopPlayback();
    else env_stage = ENV_RELEASE;
  }

  void StopPlayback() {
    env_stage = ENV_IDLE;
    env_level = 0.0f;
    armed = false;
    if (ready) player.stop();
  }

  void UpdateEnvelope() {
    switch (env_stage) {
      case ENV_ATTACK:
        env_level = attack ? min(1.0f, env_level + 1.0f / (HEMISPHERE_CLOCK_TICKS * EnvelopeMillis(attack))) : 1.0f;
        if (env_level >= 1.0f) env_stage = ENV_SUSTAIN;
        break;
      case ENV_RELEASE:
        env_level = release ? max(0.0f, env_level - 1.0f / (HEMISPHERE_CLOCK_TICKS * EnvelopeMillis(release))) : 0.0f;
        if (env_level <= 0.0f) {
          env_stage = ENV_IDLE;
          // Never replace a newer transport event with an envelope stop.
          Request pending = REQ_NONE;
          request.compare_exchange_strong(pending, REQ_STOP);
        }
        break;
      case ENV_IDLE:
      case ENV_SUSTAIN: break;
    }
  }

  void SelectSample(bool apply_cv = true) {
    const int count = folder_files[folder];
    sample = constrain(int(sample), 0, max(0, count - 1));
    folder_mod = folder;
    sample_mod = sample;
    if (!apply_cv || !sample_cv.enabled()) return;
    const float cv = file_sh ? held_file_cv.load() : sample_cv.InF();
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
    return reverse ^ (player.isPlaying() && pingpong_reverse);
  }

  float SignedRate() {
    return (reverse ^ pingpong_reverse) ? -rate_mod : rate_mod;
  }

  int StartPosition() {
    return constrain(int(start_pos) + start_cv.InRescaled(1000), 0, 999);
  }

  int RegionLength(int start) {
    return constrain(int(length_pos) + length_cv.InRescaled(1000), 1, 1000 - start);
  }

  static unsigned EnvelopeMillis(uint8_t index) {
    index = min(index, uint8_t(ENV_MAX_INDEX));
    return index < 100 ? unsigned(index) * 10 : 1000 + unsigned(index - 100) * 100;
  }

  void PrintCompact(const char* text) {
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
        else if (*text == '%')
          gfxBitmap(x, y, 3, COMPACT_PERCENT);
        x += 4;
      }
    }
    gfxPos(x, y);
  }

  void PrintRegionValue(int value) {
    char buf[4];
    snprintf(buf, sizeof(buf), "%3d", constrain((value + 5) / 10, 0, 100));
    PrintCompact(buf);
  }

  void PrintEnvelopeValue(uint8_t index) {
    char buf[6];
    snprintf(buf, sizeof(buf), "%4u", EnvelopeMillis(index));
    PrintCompact(buf);
  }

  void StartRegion(bool bounce) {
    if (!ready) return;
    pingpong_reverse = bounce ? !pingpong_reverse : false;
    const int start = StartPosition();
    const int end = start + RegionLength(start);
    const uint32_t frames = player.getFileFrames();
    if (!frames) {
      armed = false;
      env_stage = ENV_IDLE;
      env_level = 0.0f;
      return;
    }
    const uint32_t first = uint64_t(frames) * start / 1000;
    uint32_t last = uint64_t(frames) * end / 1000;
    if (last <= first) last = first + 1;
    armed = player.playRegion(first, last, SignedRate());
    if (!armed) {
      env_stage = ENV_IDLE;
      env_level = 0.0f;
      SetTimedLabel("SD Err");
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
      char path[24];
      snprintf(path, sizeof(path), "/Samples/%02u/", unsigned(bank));
      File dir = SD.open(path);
      folder_present[bank] = bool(dir);
      if (!dir) continue;
      while (folder_files[bank] < FILES_PER_FOLDER) {
        File entry = dir.openNextFile();
        if (!entry) break;
        if (!entry.isDirectory() && IsWav(entry.name())) ++folder_files[bank];
        entry.close();
      }
      dir.close();
      total_files += folder_files[bank];
    }
  }

  void LoadSample(uint8_t bank, int index) {
    ready = false;
    armed = false;
    player.close();
    loaded_name[0] = '\0';
    scrolling = false;
    loaded_folder = bank;
    loaded_sample = index;
    error_label = nullptr;
    char path[24], filename[280];
    snprintf(path, sizeof(path), "/Samples/%02u/", loaded_folder);
    File dir = SD.open(path);
    if (!dir) { ReportError(newdigate::PlaybackLoadError::NoFile); return; }
    bool found = false;
    int i = 0;
    while (true) {
      File entry = dir.openNextFile();
      if (!entry) break;
      const char* name = entry.name();
      if (!entry.isDirectory() && IsWav(name) && i++ == index) {
        const int result = snprintf(filename, sizeof(filename), "%s%s", path, name);
        found = result >= 0 && size_t(result) < sizeof(filename);
        entry.close();
        break;
      }
      entry.close();
    }
    dir.close();
    if (!found) { ReportError(newdigate::PlaybackLoadError::NoFile); return; }
    ready = player.playWav(filename);
    ReportError(player.getLoadError());
    if (ready) {
      const char* name = strrchr(filename, '/') + 1;
      snprintf(loaded_name, sizeof(loaded_name), "%.*s", int(strlen(name) - 4), name);
    }
  }

  const char* SampleLabel() {
    if (cursor != SAMPLE || !EditMode()) {
      scrolling = false;
      return "Sample";
    }
    if (!ready || loaded_folder != folder || loaded_sample != sample || !loaded_name[0]) {
      scrolling = false;
      return nullptr;
    }
    if (!scrolling) {
      scroll_start = millis();
      scrolling = true;
    }
    const size_t len = strlen(loaded_name);
    size_t offset = 0;
    if (len > 8) {
      const size_t last = len - 8;
      const uint32_t t = (millis() - scroll_start) % (1600 + 250 * last);
      if (t >= 800) offset = min(last, size_t(1 + (t - 800) / 250));
    }
    snprintf(name_label, sizeof(name_label), "%.8s", loaded_name + offset);
    return name_label;
  }
};
