/*
 * WavScan - CV-controlled sample regions
 * Based on the OneShot and WavPlay applets and TeensyVariablePlayback.
 *
 * SD card: /Samples/00/ through /Samples/99/; arbitrary 16-bit WAV filenames.
 * Regions are relative to file length; no BPM metadata is required.
 * Start/end CV is sampled on each trigger or loop cycle.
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
      PatchCable(player, ch, converter, ch);
      PatchCableF32(converter, ch, mixer[ch], 0);
      PatchCableF32(mixer[ch], 0, OutputF32(), ch);
    }
    if (SDcard_Ready) {
      player.enableInterpolation(true);
      player.setBufferInPSRAM(false);
    }
    folder_changed = true;
  }

  void Unload() {
    request.store(REQ_NONE);
    armed = false;
    ready = false;
    player.close();
    loaded_sample = -1;
    folder_count = 0;
    folder_exists = false;
    folder_changed = true;
    loaded_name[0] = '\0';
    scrolling = false;
    error_label = nullptr;
    ClearTimedLabel();
    AllowRestart();
  }

  void Reset() override {
    trigger_cv.Reset();
    reverse_cv.Reset();
    prev_gate = false;
  }

  void Controller() {
    if (!sample_sh) SelectSample();

    const bool gate = trigger_cv.Gate();
    const bool trig = trigger_cv.Clock();
    if (trig) {
      if (transport == TOGGLE && (player.isPlaying() || request.load() == REQ_PLAY))
        request.store(REQ_STOP);
      else
        Trigger();
    } else if (transport == GATE && prev_gate && !gate) {
      request.store(REQ_STOP);
    }
    prev_gate = gate;
    if (reverse_cv.Clock()) reverse = !reverse;

    float rate = 0.01f * playrate;
    if (pitch_cv) rate *= PitchToRatio(playrate_cv.In());
    else rate += playrate_cv.InF(0.0f);
    rate_mod = constrain(rate, 0.0f, 4.0f);
    if (ready) player.setPlaybackRate(SignedRate());

    float gain = dbToScalar(level) + level_cv.InF(0.0f);
    if (gain < 0.0f) gain = 0.0f;
    for (int ch = 0; ch < Channels(); ++ch) mixer[ch].gain(0, gain);
  }

  void mainloop() override {
    if (!SDcard_Ready) return;

    if (folder_changed) {
      folder_changed = false;
      const uint8_t bank = folder;
      ScanFolder(bank);
      if (folder_changed) return;
      sample = constrain(int(sample), 0, max(0, int(folder_count) - 1));
      sample_mod = sample;
      if (!sample_sh) SelectSample();
    }

    const Request req = request.exchange(REQ_NONE);
    if (req == REQ_STOP) {
      armed = false;
      if (ready) player.stop();
    }

    const int selected = sample_mod;
    const bool selection_changed = loaded_sample != selected;
    if (selection_changed && folder_count) {
      const bool was_playing = armed && (player.isPlaying() || loop_mode != ONCE);
      LoadSample(selected);
      if (req == REQ_NONE && was_playing && ready && request.load() == REQ_NONE)
        StartRegion(false);
    }

    if (req == REQ_PLAY && request.load() != REQ_STOP) {
      if (!ready && folder_count && !selection_changed) LoadSample(selected);
      if (ready && request.load() != REQ_STOP) StartRegion(false);
      else if (!folder_count) SetTimedLabel("No File");
    } else if (req != REQ_STOP && armed && !player.isPlaying()) {
      if (loop_mode == ONCE) armed = false;
      else if (request.load() != REQ_STOP) StartRegion(loop_mode == PINGPONG);
    }
  }

  void View() {
    if (!SDcard_Ready) {
      gfxPrint(4, 25, "NO SD CARD!!");
      return;
    }

    gfxPrint(1, 13, "F");
    gfxStartCursor(7, 13);
    graphics.printf("%02u", folder);
    gfxEndCursor(cursor == FOLDER, "Folder");
    if (folder_exists) gfxPixel(20, 18);

    gfxPrint(24, 13, "S");
    gfxStartCursor(30, 13);
    graphics.printf("%03u", sample_mod);
    gfxEndCursor(cursor == SAMPLE, SampleLabel());
    if (ready && loaded_sample == sample_mod) gfxPixel(50, 18);
    gfxStartCursor(56, 13);
    gfxPrint(sample_cv);
    gfxEndCursor(cursor == SAMPLE_CV, false, sample_cv.InputName(), "FileCV");

    gfxIcon(1, 23, player.isPlaying() ? PLAY_ICON : STOP_ICON);
    if (player.isPlaying()) {
      const uint32_t ms = player.positionMillis();
      // Nine characters fit beside the status icon; minutes are capped for display.
      gfxPos(10, 23);
      graphics.printf("%02lu:%02lu.%03lu", (unsigned long)min(ms / 60000, uint32_t(99)),
                      (unsigned long)(ms / 1000 % 60), (unsigned long)(ms % 1000));
    }

    if (cursor < START_POS) {
      gfxPrint(1, 33, pitch_cv ? "Pitch" : "Rate");
      gfxStartCursor(31, 33);
      graphics.printf("%3u", playrate);
      gfxEndCursor(cursor == RATE, true, nullptr, "PlayRate");
      gfxStartCursor(56, 33);
      gfxPrint(playrate_cv);
      gfxEndCursor(cursor == RATE_CV, false, playrate_cv.InputName(), "Rate CV");

      gfxPrint(1, 43, "Lvl");
      gfxStartCursor(25, 43);
      graphics.printf("%3ddB", level);
      gfxEndCursor(cursor == LEVEL, "Level");
      gfxStartCursor(56, 43);
      gfxPrint(level_cv);
      gfxEndCursor(cursor == LEVEL_CV, false, level_cv.InputName(), "Gain CV");

      gfxStartCursor(1, 53);
      gfxPrint(trigger_cv);
      if (!trigger_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 57);
      gfxEndCursor(cursor == TRIGGER_CV, false, trigger_cv.InputName(), "PlayTrig");
      gfxStartCursor(11, 53);
      gfxPrint(transport == GATE ? "Gte" : transport == TOGGLE ? "P/S" : "Trg");
      gfxEndCursor(cursor == TRIGGER_MODE, "TrigMode");
      gfxStartCursor(31, 53);
      gfxPrint(loop_mode == ONCE ? "One" : loop_mode == REPEAT ? "Rpt" : "P/P");
      gfxEndCursor(cursor == LOOP_MODE, "LoopMode");
      if (sample_sh) gfxIcon(55, 53, LINK_ICON);
      if (cursor == FILE_SH) gfxFrame(54, 52, 10, 10, true);
    } else {
      int start = StartPosition();
      int end = EndPosition(start);

      gfxPrint(1, 33, "Strt");
      gfxStartCursor(25, 33);
      PrintPercent(cursor == START_POS && EditMode() ? start_pos : start);
      gfxEndCursor(cursor == START_POS, "Start");
      gfxStartCursor(56, 33);
      gfxPrint(start_cv);
      gfxEndCursor(cursor == START_CV, false, start_cv.InputName(), "Start CV");

      gfxPrint(1, 43, length_mode ? "Len" : "End");
      gfxStartCursor(25, 43);
      PrintPercent(cursor == END_POS && EditMode() ? end_pos : length_mode ? end-start : end);
      gfxEndCursor(cursor == END_POS, true, nullptr, length_mode ? "Length" : "End");
      gfxStartCursor(56, 43);
      gfxPrint(end_cv);
      gfxEndCursor(cursor == END_CV, false, end_cv.InputName(), "End CV");

      gfxPrint(1, 53, "Dir");
      gfxIcon(28, 53, reverse ? LEFT_ICON : RIGHT_ICON);
      if (cursor == REVERSE) gfxFrame(27, 52, 10, 10, true);
      gfxStartCursor(56, 53);
      gfxPrint(reverse_cv);
      if (!reverse_cv.enabled()) gfxPixel(gfxGetPrintPosX()-1, 57);
      gfxEndCursor(cursor == REVERSE_CV, false, reverse_cv.InputName(), "Rev Trig");
    }
    gfxDisplayInputMapEditor();
  }

  void AuxButton() {
    if (EditMode() && cursor == RATE) {
      pitch_cv = !pitch_cv;
      SetTimedLabel(pitch_cv ? "1V/Oct" : "Rate CV");
    } else if (EditMode() && cursor == END_POS) {
      // Preserve the base region when switching between absolute end and length.
      end_pos = length_mode ? min(1000, int(start_pos) + end_pos)
                            : max(1, int(end_pos) - start_pos);
      length_mode = !length_mode;
      SetTimedLabel(length_mode ? "Length" : "End");
    } else if (player.isPlaying() || request.load() == REQ_PLAY) {
      request.store(REQ_STOP);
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
        IndexedInput(END_CV, end_cv),
        IndexedInput(REVERSE_CV, reverse_cv))) return;

    if (cursor == FILE_SH) {
      sample_sh = !sample_sh;
      SetTimedLabel(sample_sh ? "File S&H" : "File Live");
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
      return;
    }
    ClearTimedLabel();
    if (EditSelectedInputMap(direction)) return;
    switch (cursor) {
      case FOLDER:
        folder = constrain(folder + direction, 0, 99);
        folder_changed = true;
        break;
      case SAMPLE:
        sample = constrain(int(sample) + direction, 0, max(0, int(folder_count) - 1));
        sample_mod = sample;
        break;
      case SAMPLE_CV: sample_cv.ChangeSource(direction); break;
      case RATE: playrate = constrain(int(playrate) + direction, 0, 400); break;
      case RATE_CV: playrate_cv.ChangeSource(direction); break;
      case LEVEL: level = constrain(level + direction, -90, 12); break;
      case LEVEL_CV: level_cv.ChangeSource(direction); break;
      case TRIGGER_CV: trigger_cv.ChangeSource(direction); break;
      case TRIGGER_MODE: transport = constrain(transport + direction, 0, 2); break;
      case LOOP_MODE: loop_mode = constrain(loop_mode + direction, 0, 2); break;
      case START_POS: start_pos = constrain(int(start_pos) + direction, 0, 999); break;
      case START_CV: start_cv.ChangeSource(direction); break;
      case END_POS: end_pos = constrain(int(end_pos) + direction, 1, 1000); break;
      case END_CV: end_cv.ChangeSource(direction); break;
      case REVERSE_CV: reverse_cv.ChangeSource(direction); break;
      default: break;
    }
  }

  void OnDataRequest(std::array<uint64_t, CONFIG_SIZE>& data) override {
    request.store(REQ_NONE);
    armed = false;
    if (ready) player.stop();
    data[0] = PackPackables(folder, sample, sample_cv, playrate, level);
    data[1] = PackPackables(playrate_cv, level_cv, trigger_cv);
    data[2] = PackPackables(start_pos, end_pos, start_cv, end_cv);
    data[3] = PackPackables(reverse_cv, transport, loop_mode,
                            pack<1>(sample_sh), pack<1>(pitch_cv),
                            pack<1>(length_mode), pack<1>(reverse));
  }

  void OnDataReceive(const std::array<uint64_t, CONFIG_SIZE>& data) override {
    UnpackPackables(data[0], folder, sample, sample_cv, playrate, level);
    UnpackPackables(data[1], playrate_cv, level_cv, trigger_cv);
    UnpackPackables(data[2], start_pos, end_pos, start_cv, end_cv);
    UnpackPackables(data[3], reverse_cv, transport, loop_mode,
                            pack<1>(sample_sh), pack<1>(pitch_cv),
                            pack<1>(length_mode), pack<1>(reverse));
    folder = constrain(int(folder), 0, 99);
    transport = constrain(int(transport), 0, 2);
    loop_mode = constrain(int(loop_mode), 0, 2);
    playrate = min(playrate, uint16_t(400));
    level = constrain(int(level), -90, 12);
    start_pos = min(start_pos, uint16_t(999));
    end_pos = constrain(int(end_pos), 1, 1000);
    request.store(REQ_STOP);
    folder_changed = true;
  }

protected:
  void SetHelp() override {}

private:
  enum Cursor {
    FOLDER, SAMPLE, SAMPLE_CV, RATE, RATE_CV, LEVEL, LEVEL_CV,
    TRIGGER_CV, TRIGGER_MODE, LOOP_MODE, FILE_SH,
    START_POS, START_CV, END_POS, END_CV, REVERSE, REVERSE_CV, NUM_PARAMS
  };
  enum { RETRIG, GATE, TOGGLE };
  enum { ONCE, REPEAT, PINGPONG };
  enum Request : uint8_t { REQ_NONE, REQ_PLAY, REQ_STOP };

  int cursor = 0;
  uint8_t folder = 0;
  uint16_t sample = 0, sample_mod = 0;
  uint16_t playrate = 100, start_pos = 0, end_pos = 1000; // tenths of percent for region
  int8_t level = -3;
  uint8_t transport = RETRIG, loop_mode = ONCE;
  bool sample_sh = false, pitch_cv = false, length_mode = false, reverse = false;
  CVInputMap sample_cv, playrate_cv, level_cv, start_cv, end_cv;
  DigitalInputMap trigger_cv, reverse_cv;

  AudioPlaySdResmp player;
  AudioConvertI16toF32Multi<STEREO> converter;
  AudioMixer4_F32 mixer[2];

  std::atomic<Request> request{REQ_NONE};
  volatile float rate_mod = 1.0f;
  bool prev_gate = false, pingpong_reverse = false, armed = false;
  bool ready = false, folder_changed = true, folder_exists = false;
  uint16_t folder_count = 0;
  int loaded_sample = -1;
  uint8_t loaded_folder = 0;
  const char* error_label = nullptr;
  char loaded_name[256] = {}, name_label[9] = {};
  bool scrolling = false;
  uint32_t scroll_start = 0;

  void Trigger() {
    if (sample_sh) SelectSample();
    request.store(REQ_PLAY);
  }

  void SelectSample() {
    if (folder_count)
      sample_mod = constrain(int(sample) + sample_cv.InRescaled(folder_count), 0, int(folder_count) - 1);
    else sample_mod = 0;
  }

  float SignedRate() {
    return (reverse ^ pingpong_reverse) ? -rate_mod : rate_mod;
  }

  int StartPosition() {
    return constrain(int(start_pos) + start_cv.InRescaled(1000), 0, 999);
  }

  int EndPosition(int start) {
    const int value = int(end_pos) + end_cv.InRescaled(1000);
    return constrain(length_mode ? start + value : value, start + 1, 1000);
  }

  void PrintPercent(int value) {
    if (value == 1000) gfxPrint(" 100%");
    else graphics.printf("%2d.%1d%%", value / 10, value % 10);
  }

  void StartRegion(bool bounce) {
    if (!ready) return;
    pingpong_reverse = bounce ? !pingpong_reverse : false;
    const int start = StartPosition();
    const int end = EndPosition(start);
    const uint32_t frames = player.getFileFrames();
    if (!frames) { armed = false; return; }
    const uint32_t first = uint64_t(frames) * start / 1000;
    uint32_t last = uint64_t(frames) * end / 1000;
    if (last <= first) last = first + 1;
    armed = player.playRegion(first, last, SignedRate());
    if (!armed) SetTimedLabel("SD Err");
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

  void ScanFolder(uint8_t bank) {
    ready = false;
    armed = false;
    player.close();
    loaded_sample = -1;
    loaded_name[0] = '\0';
    scrolling = false;
    folder_count = 0;
    folder_exists = false;
    error_label = nullptr;
    loaded_folder = bank;
    char path[24];
    snprintf(path, sizeof(path), "/Samples/%02u/", bank);
    File dir = SD.open(path);
    if (!dir) { error_label = "No File"; return; }
    folder_exists = true;
    uint16_t count = 0;
    while (count < 1000) {
      File entry = dir.openNextFile();
      if (!entry) break;
      if (!entry.isDirectory() && IsWav(entry.name())) ++count;
      entry.close();
    }
    dir.close();
    folder_count = count;
    if (!count) error_label = "No File";
  }

  void LoadSample(int index) {
    ready = false;
    armed = false;
    player.close();
    loaded_name[0] = '\0';
    scrolling = false;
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
    if (!ready || loaded_sample != sample_mod || !loaded_name[0]) {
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
