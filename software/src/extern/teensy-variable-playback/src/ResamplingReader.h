#ifndef TEENSYAUDIOLIBRARY_RESAMPLINGREADER_H
#define TEENSYAUDIOLIBRARY_RESAMPLINGREADER_H

#include <Arduino.h>
#include <cstdint>
#include <atomic>
#include "RegionFade.h"
#include "loop_type.h"
#include "PlaybackMemory.h"
#include "PlaybackLoadError.h"
#include "PlaybackCriticalSection.h"
#include <type_traits>
#include "interpolation.h"
#include "waveheaderparser.h"

namespace newdigate {

template<class TArray, class TFile>
class ResamplingReader {
public:

    constexpr uint32_t B2M() {
      return (uint32_t)((double)4294967296000.0 / double(_file_sample_rate) / 2.0);
      // 97352592 when sample rate is 44.1kHz
    }

    enum PlayState {
        STOPPED = 0,
        PLAYING = 1,
        PAUSED, // loaded and parsed, but not playing
    };

    ResamplingReader() {
    }
    virtual ~ResamplingReader() {
        releaseRegionCrossfade();
    }

    virtual TFile open(char *filename) = 0;
    virtual TArray* createSourceBuffer() = 0;
    virtual TArray* createSourceBuffer(TFile& file) {return nullptr;};
    virtual int16_t getSourceBufferValue(long index) = 0;
    virtual void close(void) = 0;
    virtual void retrig_process(void) { };
    virtual bool readRegionCache(uint32_t, int16_t*, size_t) { return false; }
    virtual void fileLoadProgress() {}


    void begin(void) 
    {
        releaseRegionCrossfade();
        if (_interpolationType != ResampleInterpolationType::resampleinterpolation_none) {
            initializeInterpolationPoints();
        }
        _play_state = STOPPED;
        _crossfade = 0.0;
        if (_play_start == play_start::play_start_sample)
            _bufferPosition1 = _header_offset;
        else
            _bufferPosition1 = _header_offset + _loop_start;
        _file_size = 0;
        _file_samples = 0;
        _regionEnd = 0;
    }

    // length is in samples
    bool playRaw(TArray *array, uint32_t length, uint16_t numChannels)
    {
        _sourceBuffer = array;
        stop();
        releaseRegionCrossfade();
        _regionEnd = 0;

        _header_offset = 0;
        _file_samples = length;
        _file_size = length * 2 * numChannels;
        _loop_start = 0;
        _loop_finish = length;
        setNumChannels(numChannels);

        reset();
        _play_state = PLAYING;
        return true;
    }

    bool playRaw(TArray *array, uint16_t numChannels) {
        return playRaw(array, false, numChannels); 
    }

    bool playWav(TArray *array, uint32_t length) {
        return playRaw(array, true); 
    }

    bool playWav(TArray *array) {
        bool result = false;
        
        do
        {
            wav_header hdr;
            unsigned infoTagsSize;
            wav_data_header wav_data_hdr;           
            
            if (!WaveHeaderParser::readWaveHeaderFromBuffer((char*) array, hdr))
                break;
            
            // make unwarranted assumptions about the header format
            // by using a magic number...
            if (!WaveHeaderParser::readChunk((unsigned char*) array, 36, infoTagsSize))
                break;
            
            if (!WaveHeaderParser::readDataHeader((unsigned char*) array, 36 + infoTagsSize, wav_data_hdr))
                break;
                        
            result = playRaw((TArray*)((char*) array + (36 + infoTagsSize + sizeof wav_data_hdr)), 
                             wav_data_hdr.data_bytes / hdr.num_channels / 2, 
                             hdr.num_channels); 
        } while (0);
        
        return result;
    }

    PlaybackLoadError getLoadError() const { return _loadError; }

    bool play(const char *filename, bool isWave, uint16_t numChannelsIfRaw = 0, bool startPaused = true, bool preload = true)
    {
        close();
        _regionEnd = 0; // full-file playback unless a region is explicitly selected
        _loadError = PlaybackLoadError::NoRam;

        if (!isWave) // if raw file, then hardcode the numChannels as per the parameter
            setNumChannels(numChannelsIfRaw);

        if (!filename) {
            _loadError = PlaybackLoadError::NoFile;
            return false;
        }
        const size_t bytes = strlen(filename) + 1;
        if (!playbackRAM2Available(bytes)) return false;
        _filename = new (std::nothrow) char[bytes];
        if (!_filename) return false;
        memcpy(_filename, filename, bytes);

        TFile file = open(_filename);
        fileLoadProgress();
		
        if (!file) {
            _loadError = PlaybackLoadError::NoFile;
            //Serial.printf("Not able to open file: %s\n", _filename);
            if (_filename) delete [] _filename;
            _filename = nullptr;
            return false;
        }

        _tempo_bpm = 0.0;
        _file_size = file.size();
        auto fail = [&](PlaybackLoadError error) {
            file.close();
            close();
            _loadError = error;
            return false;
        };

        // Past EOF means an incomplete WAV; a failed read within the file is I/O.
        auto readHeaderAt = [&](uint32_t offset, char* buf, size_t count) {
            if (offset > _file_size || count > _file_size - offset)
                return PlaybackLoadError::BadWav;
            if constexpr (std::is_void<decltype(file.seek(offset))>::value) {
                file.seek(offset);
            } else if (!file.seek(offset)) {
                return PlaybackLoadError::FileIO;
            }
            const bool ok = file.read(buf, count) == int(count);
            fileLoadProgress();
            return ok ? PlaybackLoadError::None : PlaybackLoadError::FileIO;
        };

        if (isWave) {
            wav_header wav_header;
            wav_data_header data_header;

            // first 12 bytes should be "RIFF", size, "WAVE"
            char buffer[32];
            auto error = readHeaderAt(0, buffer, 12);
            if (error != PlaybackLoadError::None) return fail(error);
            if (!WaveHeaderParser::readWaveHeaderFromBuffer(buffer, wav_header))
                return fail(PlaybackLoadError::BadWav);

            // read in next chunk header
            error = readHeaderAt(12, buffer, 8);
            if (error != PlaybackLoadError::None) return fail(error);
            int bytesRead;

            unsigned dataChunkOffset = 12, chunkSize = 0;
            while (!WaveHeaderParser::readChunk((unsigned char *)buffer, 0, chunkSize))
            {
                if (chunkSize < 8 || chunkSize > _file_size - dataChunkOffset)
                    return fail(PlaybackLoadError::BadWav);
                if (   buffer[0] == 'f'
                    && buffer[1] == 'm'
                    && buffer[2] == 't'
                    && buffer[3] == ' ' )
                {
                  //Serial.printf("Found 'fmt ' chunk!");
                  // found the format header, need 16 more bytes
                  if (chunkSize < 24) return fail(PlaybackLoadError::BadWav);
                  error = readHeaderAt(dataChunkOffset + 8, buffer + 8, 16);
                  if (error != PlaybackLoadError::None) return fail(error);
                  if (!WaveHeaderParser::parseFormatChunk(buffer, wav_header) ||
                      wav_header.bit_depth != 16 ||
                      (wav_header.audio_format != 1 && wav_header.audio_format != 0xfffe))
                      return fail(PlaybackLoadError::BadWav);
                  setNumChannels(wav_header.num_channels);
                  _file_sample_rate = wav_header.sample_rate;
                } else if (
                        buffer[0] == 'i'
                     && buffer[1] == 'd'
                     && buffer[2] == '3' )
                {
                  //Serial.println("Found 'id3' chunk");

                  size_t sz = 512;
                  char id3buf[sz];
                  sz = file.read(id3buf, chunkSize > sz ? sz : chunkSize);
                  fileLoadProgress();
                  uint16_t tempo = WaveHeaderParser::getBPMfromID3(id3buf, sz);
                  if (tempo) _tempo_bpm = tempo;
                } else if (
                       buffer[0] == 'a'
                    && buffer[1] == 'c'
                    && buffer[2] == 'i'
                    && buffer[3] == 'd' )
                {
                  //Serial.printf("Found 'acid' chunk, size=%u\n", chunkSize);
                  // acid chunk should always be 24 bytes, excluding 8-byte header
                  bytesRead = file.read(buffer, 24);
                  fileLoadProgress();
                  if (24 == bytesRead) {
                    float tempo = WaveHeaderParser::getBPMfromAcid(buffer);
                    if (tempo) _tempo_bpm = tempo;
                  }
                }

                // other chunks, including "JUNK" are simply ignored

                //Serial.printf("Done checking chunk, size %u bytes\n", chunkSize);
                dataChunkOffset += chunkSize; // includes 8-byte header size

                // read in next chunk header
                error = readHeaderAt(dataChunkOffset, buffer, 8);
                if (error != PlaybackLoadError::None) return fail(error);
            }
            //Serial.printf("Found 'data' chunk at %u, size: %u bytes", dataChunkOffset, chunkSize);
            if (!wav_header.num_channels || !wav_header.sample_rate)
                return fail(PlaybackLoadError::BadWav);

            if (!_tempo_bpm) {
              // check for metadata after the data chunk
              unsigned afterData = dataChunkOffset + chunkSize;
              do {
                file.seek(afterData);
                bytesRead = file.read(buffer, 8);
                fileLoadProgress();
                if (bytesRead != 8) break;

                if (    buffer[0] == 'i'
                     && buffer[1] == 'd'
                     && buffer[2] == '3' )
                {
                  //Serial.println("Found 'id3' chunk after 'data'");

                  size_t sz = 512;
                  char id3buf[sz];
                  sz = file.read(id3buf, chunkSize > sz ? sz : chunkSize);
                  fileLoadProgress();
                  uint16_t tempo = WaveHeaderParser::getBPMfromID3(id3buf, sz);
                  if (tempo) _tempo_bpm = tempo;

                  break;
                }

                afterData += static_cast<uint32_t>(buffer[7] << 24 | buffer[6] << 16 | buffer[5] << 8 | buffer[4]);
                afterData += 8;
              } while (afterData < _file_size);
            }

            // jump back to data chunk
            error = readHeaderAt(dataChunkOffset, buffer, 8);
            if (error != PlaybackLoadError::None) return fail(error);

            if (!WaveHeaderParser::readDataHeader((unsigned char *)buffer, 0, data_header))
                return fail(PlaybackLoadError::BadWav);

            _header_offset = (8 + dataChunkOffset) / 2;
            _file_samples = ((data_header.data_bytes) / 2);
        } else
            _file_samples = _file_size / 2;

        if (_file_size <= _header_offset * sizeof(int16_t))
            return fail(PlaybackLoadError::BadWav);

        if (_numChannels <= 0 || _numChannels > int(MAX_CHANNELS) ||
            _file_sample_rate <= 0)
            return fail(PlaybackLoadError::BadWav);
        const uint32_t availableWords = _file_size / 2 - _header_offset;
        if (_file_samples > availableWords) _file_samples = availableWords;
        _file_samples /= _numChannels;
        if (!_file_samples)
            return fail(PlaybackLoadError::BadWav);
        _loop_start = 0;
        _loop_finish = _file_samples;

        _sourceBuffer = createSourceBuffer(file);
        if (!_sourceBuffer)
            return fail(PlaybackLoadError::NoRam);
        setLoopType(_loopType);
        setLoopStart(/*_samples_to_start*/(_loop_start));
        setLoopFinish(/*_samples_to_start*/(_loop_finish));
        // Region players can defer the initial preload until the target
        // region is selected, avoiding a redundant read from file start.
        if (preload || !startPaused) {
            reset();
            if (_play_state != PAUSED) {
                _loadError = _sourceBuffer->getPreloadError();
                close();
                return false;
            }
        }

        _loadError = PlaybackLoadError::None;
        _play_state = startPaused ? PAUSED : PLAYING;
        return true;
    }
	
    size_t preLoadBuffers(int firstSample, bool bufferInPSRAM, bool forwards = true)
    {			
        return _sourceBuffer->preLoadBuffers(firstSample, bufferInPSRAM, forwards);
    }
	
	size_t getBufferSize(void) { return _sourceBuffer?_sourceBuffer->getBufferSize():-1; }
	void resetStatus(void) { if (_sourceBuffer) _sourceBuffer->resetStatus(); }
	void getStatus(char* buf) { if (_sourceBuffer) _sourceBuffer->getStatus(buf); }
    void triggerReload(void) {
        // A complete cached region needs no SD reads while repeating.
        if (_regionCacheFrames && _regionCacheFrames == _regionEnd - _regionStart) return;
        if (_sourceBuffer) {
            float rate;
            uint32_t position;
            {
                // The audio ISR advances these together; on a 32-bit MCU
                // the double playback rate must not be read in two epochs.
                PlaybackCriticalSection lock;
                rate = float(_playbackRate);
                position = _bufferPosition1;
            }
            _sourceBuffer->triggerReload(rate, position);
        }
    }

    bool playRaw(const char *filename, uint16_t numChannelsIfRaw){
        return play(filename, false, numChannelsIfRaw);
    }

    bool playWav(const char *filename){
        return play(filename, true);
    }

    bool play()
    {
        if (isPlaying()) {
            stop();
        }
        if (available()) {
            reset();
            if (!available()) return false;
            _play_state = PLAYING;
            return true;
        }
        return false;
    }
    void stop(void)
    {
        _play_state = STOPPED;
    }

    bool isPlaying(void) { return PLAYING == _play_state; }

    unsigned int read(void **buf, uint16_t nsamples) {
        if (PLAYING != _play_state) return 0;
        if (_streamRegion && _regionEnd) return readStreamingRegion(buf, nsamples);
        if (_regionCacheFrames) return readCrossfadedRegion(buf, nsamples);

        // Consume speed changes at the audio block boundary.
        if (_loopType == looptype_none && !_useDualPlaybackHead) {
            _playbackRate = _requestedRate;
            const int direction = (_playbackRate > 0) - (_playbackRate < 0);
            if (direction && direction != _lastDirection) {
                _remainder = 0.0;
                for (size_t ch = 0; ch < MAX_CHANNELS; ++ch)
                    _numInterpolationPoints[ch] = 0;
                _lastDirection = direction;
            }
        }

        int16_t *index[_numChannels];
        unsigned int count = 0;

        for (int channel=0; channel < _numChannels; channel++) {
            index[channel] = (int16_t*)buf[channel];
        }

        const uint32_t fadeFrames = _regionEnd ? _regionFadeFrames.load() : 0;
        const bool regionFadesActive = _regionEnd && (fadeFrames || _regionFadeOut.load());
        while (count < nsamples) 
		{
			// only needs doing once per sample, not repeatedly for every channel
			if (_useDualPlaybackHead)
				_updateCrossfade();

			// get a new sample for each channel
            for (int channel=0; channel < _numChannels; channel++) 
			{
				bool readOK = false;
				
				while (!readOK)
				{
					readOK = readNextValue(index[channel], channel);
					
					if (readOK) 
					{
						if (channel == _numChannels - 1)
							count++;
						index[channel]++;
					}
					else 
					{
						// we have reached the end of the file: this is true for all channels
						// so the early return if we're not looping doesn't fail to load
						// data that it should
						_crossfadeState = 0;
						switch (_loopType) 
						{
							case looptype_repeat:
							{
								if (_playbackRate >= 0.0) 
									_bufferPosition1 = _samples_to_start(_loop_start);
								else
									_bufferPosition1 = _samples_to_start(_loop_finish - _numChannels);
								break;
							}

							case looptype_pingpong:
							{
								if (_playbackRate >= 0.0) {
									_bufferPosition1 = _samples_to_start(_loop_finish - _numChannels);
								}
								else {
									if (_play_start == play_start::play_start_sample)
										_bufferPosition1 = _header_offset;
									else
										_bufferPosition1 = _samples_to_start(_loop_start);
								}
								_playbackRate = -_playbackRate;
								break;
							}            

							case looptype_none:            
							default:
							{
								//Serial.printf("end of loop...\n");
								/* no looping - return the number of (resampled) bytes returned... */
								// close(); // can't close(), called from update interrupt!
								return count;
							}
						}   
					}
				}
			}		
			
            // Region fades are shared by all channels and evaluated per output frame.
            if (regionFadesActive) {
                float gain = 1.0f;
                if (fadeFrames) {
                    const double position = double(_bufferPosition1 - _samples_to_start(_regionStart)) / _numChannels + _remainder;
                    gain = regionBoundaryGain(position, _regionEnd - _regionStart, _playbackRate, fadeFrames);
                }
                const uint32_t down = _regionFadeOut.load();
                if (down) {
                    gain *= regionTransitionGain(down);
                    if (down & 0xffffu) _regionFadeOut.fetch_sub(1);
                }
                if (gain < 1.0f)
                    for (int ch = 0; ch < _numChannels; ++ch)
                        index[ch][-1] = int16_t(index[ch][-1] * gain);
            }

			// All channels done: step buffer positions on
            _remainder += _playbackRate;

            auto delta = static_cast<signed int>(_remainder);
            _remainder -= static_cast<double>(delta);
            if (_loopType == looptype_none && !_useDualPlaybackHead) {
                const int64_t next = int64_t(_bufferPosition1) + int64_t(delta) * _numChannels;
                const uint32_t start = _regionEnd ? _samples_to_start(_regionStart) : _header_offset;
                const uint32_t end = _samples_to_start(_regionEnd ? _regionEnd : _file_samples);
                if (next < int64_t(start) || next >= int64_t(end)) {
                    // A fast or fractional rate can step over the endpoint;
                    // stop on a zero sample rather than a nonzero fade tail.
                    if (fadeFrames && _regionEnd && _regionEnd - _regionStart >= 3)
                        for (int ch = 0; ch < _numChannels; ++ch) index[ch][-1] = 0;
                    _bufferPosition1 = next < int64_t(start)
                        ? (start ? start - 1 : UINT32_MAX) : end;
                    return count;
                }
                _bufferPosition1 = uint32_t(next);
            } else {
                _bufferPosition1 += (delta * _numChannels);
            }
			if (0 != _crossfadeState)  // doing a cross-fade
			{
				if (_loopType == loop_type::looptype_pingpong) // bufferPosition2 is going opposite to bufferPosition1
					_bufferPosition2 -= (delta * _numChannels);
				else
					_bufferPosition2 += (delta * _numChannels);
			}
        }
        return count;
    }

private:
    // Independent interpolation for both heads, using the immutable edge cache
    // wherever possible. No file access or allocation occurs in the audio ISR.
    int16_t regionSample(int64_t frame, int channel) {
        if (frame < 0) frame = 0;
        const uint32_t length = _regionEnd - _regionStart;
        if (frame >= int64_t(length)) frame = length - 1;
        const uint32_t fileFrame = _regionStart + uint32_t(frame);
        if (fileFrame >= _regionCacheStart && fileFrame - _regionCacheStart < _regionCacheFrames)
            return _regionCache[(fileFrame - _regionCacheStart) * _numChannels + channel];
        return getSourceBufferValue(_samples_to_start(fileFrame) + channel);
    }

    float regionInterpolated(double pos, int channel) {
        const int64_t frame = int64_t(floor(pos));
        const float f = pos - double(frame);
        const int16_t b = regionSample(frame, channel);
        if (!f || _interpolationType == resampleinterpolation_none) return b;
        const int16_t c = regionSample(frame + 1, channel);
        if (_interpolationType == resampleinterpolation_linear) return b + f * (c - b);
        return fastinterpolate(regionSample(frame - 1, channel), b, c,
                               regionSample(frame + 2, channel), 1.0f + f);
    }

    // A single fractional playback head. The F32 region player owns all
    // envelopes and transitions; this reader only supplies bounded samples.
    unsigned int readStreamingRegion(void **buf, uint16_t nsamples) {
        _playbackRate = _requestedRate;
        const uint32_t length = _regionEnd - _regionStart;
        unsigned int count = 0;
        for (; count < nsamples && _regionPosition >= 0.0 &&
               _regionPosition < length; ++count) {
            for (int ch = 0; ch < _numChannels; ++ch)
                static_cast<int16_t*>(buf[ch])[count] =
                    int16_t(regionInterpolated(_regionPosition, ch));
            _regionPosition += _playbackRate;
        }
        if (_regionPosition < 0.0)
            _bufferPosition1 = _samples_to_start(_regionStart) - 1;
        else if (_regionPosition >= length)
            _bufferPosition1 = _samples_to_start(_regionEnd);
        else
            _bufferPosition1 = _samples_to_start(_regionStart + uint32_t(_regionPosition));
        return count;
    }

    unsigned int readCrossfadedRegion(void **buf, uint16_t nsamples) {
        const uint32_t length = _regionEnd - _regionStart;
        // Keep the two heads at the captured rate until their overlap ends.
        _playbackRate = _regionRetrigRemaining ? _regionRetrigRate : _requestedRate;
        const double speed = fabs(_playbackRate);
        const bool reverse = _playbackRate < 0.0 || (!speed && _lastDirection < 0);
        const int direction = reverse ? -1 : 1;
        const uint32_t fade = _regionFadeFrames.load();
        const double fadeWidth = fmin(double(fade) * speed, (length - 1) * 0.5);
        const bool directionChanged = _lastDirection && direction != _lastDirection;
        if (directionChanged) {
            _regionOverlap = 0.0;
            _regionInSeam = false;
            for (int ch = 0; ch < _numChannels; ++ch) _regionSlewFrom[ch] = _regionLast[ch];
            _regionSlew = _regionSlewTotal = uint32_t(AUDIO_SAMPLE_RATE_EXACT * 0.002f);
        }
        _lastDirection = direction;
        // Leave at least 2048 source frames cached after the overlap in
        // long files, giving the SD reload event time to catch up.
        const uint32_t usable = _regionCacheFrames == length
            ? _regionCacheFrames : _regionCacheFrames - 2048;
        const double width = fmin(fadeWidth, usable > 2 ? usable - 2.0 : 0.0);
        const bool repeat = _regionRepeat.load() && fade && reverse == _regionCacheReverse &&
            width >= speed * 2.0 && width >= 2.0;
        unsigned int count = 0;
        for (; count < nsamples; ++count) {
            const double travel = reverse ? length - 1.0 - _regionPosition : _regionPosition;
            if (_regionRetrigRemaining) {
                // The outgoing head stays on the SD window. The incoming head
                // is entirely in the edge cache until the overlap has ended.
                const float t = float(_regionRetrigTotal - _regionRetrigRemaining) /
                                float(_regionRetrigTotal - 1);
                const float mix = t * t * (3.0f - 2.0f * t);
                float gain = 1.0f;
                if (fadeWidth > 0.0 && !_regionRetrigHold) {
                    if (_regionFirstPass)
                        gain = float(fmax(0.0, fmin(1.0, travel / fadeWidth)));
                    if (!repeat)
                        gain = fmin(gain, float(fmax(0.0, fmin(1.0, (length - travel - speed) / fadeWidth))));
                }
                const uint32_t down = _regionFadeOut.load();
                if (down & 0xffffu) _regionFadeOut.fetch_sub(1);
                for (int ch = 0; ch < _numChannels; ++ch) {
                    const float old = _regionRetrigHold ? _regionRetrigFrom[ch]
                        : regionInterpolated(_regionPosition, ch) * gain;
                    const float incoming = regionInterpolated(_regionRetrigPosition, ch);
                    float y = (old + mix * (incoming - old)) * regionTransitionGain(down);
                    // Match the last rendered frame at the retrigger boundary,
                    // then remove the correction while both heads keep moving.
                    if (_regionRetrigRemaining == _regionRetrigTotal)
                        _regionRetrigCorrection[ch] = float(_regionLast[ch]) - y;
                    const float correction = fmax(0.0f, 1.0f -
                        float(_regionRetrigTotal - _regionRetrigRemaining) /
                        float(_regionRetrigCorrectionFrames));
                    y += correction * correction * _regionRetrigCorrection[ch];
                    y = fmax(-32768.0f, fmin(32767.0f, y));
                    _regionLast[ch] = static_cast<int16_t>(y);
                    static_cast<int16_t*>(buf[ch])[count] = _regionLast[ch];
                }
                if (!_regionRetrigHold)
                    _regionPosition += direction * speed;
                _regionRetrigPosition += direction * speed;
                if (!--_regionRetrigRemaining) {
                    _regionPosition = _regionRetrigPosition;
                    _regionFirstPass = false;
                }
                continue;
            }
            if (travel >= length || travel < -1.0) break;

            if (!_regionInSeam && repeat && travel >= length - width) {
                _regionOverlap = width;
                _regionInSeam = true;
            }
            const double incoming = travel - (length - _regionOverlap);
            const float t = _regionInSeam
                ? float(fmax(0.0, fmin(1.0, incoming / _regionOverlap))) : 0.0f;
            // Complementary smoothstep weights: no gain dip or boost for
            // correlated material, and zero slope at either end.
            const float mix = t * t * (3.0f - 2.0f * t);
            float gain = 1.0f;
            if (fadeWidth > 0.0) {
                if (_regionFirstPass)
                    gain = float(fmax(0.0, fmin(1.0, travel / fadeWidth)));
                if (!_regionInSeam && !repeat)
                    gain = fmin(gain, float(fmax(0.0, fmin(1.0, (length - travel - speed) / fadeWidth))));
            }
            const uint32_t down = _regionFadeOut.load();
            if (down) {
                gain *= regionTransitionGain(down);
                if (down & 0xffffu) _regionFadeOut.fetch_sub(1);
            }
            if (_regionExit)
                gain *= float(_regionExit - 1) / float(_regionExitTotal - 1);
            for (int ch = 0; ch < _numChannels; ++ch) {
                float y = regionInterpolated(_regionPosition, ch);
                if (_regionInSeam) {
                    const double head = reverse ? length - 1.0 - incoming : incoming;
                    y += mix * (regionInterpolated(head, ch) - y);
                }
                y *= gain;
                if (_regionSlew && !_regionExit && !down)
                    y += float(_regionSlew - 1) / float(_regionSlewTotal - 1) * (_regionSlewFrom[ch] - y);
                if ((fade || _regionExit) && !_regionInSeam && travel + speed >= length) y = 0.0f;
                if (y > 32767.0f) y = 32767.0f;
                if (y < -32768.0f) y = -32768.0f;
                _regionLast[ch] = static_cast<int16_t>(y);
                static_cast<int16_t*>(buf[ch])[count] = _regionLast[ch];
            }
            if (_regionSlew) --_regionSlew;
            if (_regionExit && !--_regionExit) {
                _regionPosition = reverse ? -1.0 : length;
                ++count;
                break;
            }

            double next = travel + speed;
            if (next >= length && _regionInSeam) {
                const double period = length - _regionOverlap;
                // A sudden high rate may skip more than one very short loop.
                next = _regionOverlap + fmod(next - length, period);
                _regionOverlap = 0.0;
                _regionInSeam = false;
                _regionFirstPass = false;
                if (!_regionRepeat.load()) {
                    // An edit may arrive during an overlap. Finish that
                    // overlap, then fade out quickly and let WavScan reselect.
                    _regionExit = _regionExitTotal = uint32_t(AUDIO_SAMPLE_RATE_EXACT * 0.002f);
                }
            }
            _regionPosition = reverse ? length - 1.0 - next : next;
            if (next >= length) {
                ++count;
                break;
            }
        }
        // Publish the primary head to the existing SD reload and UI code.
        if (_regionPosition < -0.999999)
            _bufferPosition1 = _samples_to_start(_regionStart) - 1;
        else if (_regionPosition >= length)
            _bufferPosition1 = _samples_to_start(_regionEnd);
        else
            _bufferPosition1 = _samples_to_start(_regionStart + uint32_t(fmax(0.0, _regionPosition)));
        return count;
    }

	void _updateCrossfade(void)
	{           
		if (_playbackRate >= 0.0) {
    // read the sample value for given channel and store it at the location pointed to by the pointer 'value'
			if (_crossfadeState == 0 && _bufferPosition1 >= _samples_to_start(_loop_finish - _crossfadeDurationInSamples)) {
				_bufferPosition2 = _loopType == loop_type::looptype_pingpong
											?_loop_finish
											:_loop_start;
				_bufferPosition2 = _samples_to_start(_bufferPosition2);
				_crossfadeState = 1;
			}
			
			//*/
		} else {
			// See if playback has reached start of crossfade zone
			if (_crossfadeState == 0 && _bufferPosition1 <= _samples_to_start(_loop_start + _crossfadeDurationInSamples)) {
				_bufferPosition2 = _loopType == loop_type::looptype_pingpong
											?_loop_start
											:_loop_finish;
				_bufferPosition2 = _samples_to_start(_bufferPosition2);
				_crossfadeState = 1;
			}
		}
		
		// Compute or terminate crossfade
		if (_crossfadeState == 1) 
		{
			if ((_loopType == loop_type::looptype_pingpong) != (_playbackRate > 0.0)) // bufferPosition2 is going forwards from start
			{
				if (_bufferPosition2 > _samples_to_start(_loop_start + _crossfadeDurationInSamples))
				{
					_bufferPosition1 = _bufferPosition2;
					_crossfadeState = 0; // stop crossfade
				}
				else // amount of audio from _bufferPosition1 to use						
					_crossfade = 1.0 - ((_bufferPosition2 - _samples_to_start(_loop_start) ) / _numChannels / static_cast<double>(_crossfadeDurationInSamples));
			}
			else // bufferPosition2 is going backwards from finish
			{
				if (_bufferPosition2 < _samples_to_start(_loop_finish - _crossfadeDurationInSamples))
				{
					_bufferPosition1 = _bufferPosition2;
					_crossfadeState = 0; // stop crossfade
				}
				else // amount of audio from _bufferPosition1 to use						
					_crossfade = 1.0 - ((_samples_to_start(_loop_finish) - _bufferPosition2) / _numChannels / static_cast<double>(_crossfadeDurationInSamples));
			}
			
			// We never cause the caller to reverse playback when using 
			// crossfade, so we have to do it ourselves here
			if (0 == _crossfadeState && _loopType == loop_type::looptype_pingpong)
				_playbackRate = -_playbackRate;
		}
	}

    // read the sample value for given channel and store it at the location pointed to by the pointer 'value'
    bool readNextValue(int16_t *value, uint16_t channel) {
        if (!_useDualPlaybackHead && _loopType == looptype_none) {
            const uint32_t start = _regionEnd ? _samples_to_start(_regionStart) : _header_offset;
            const uint32_t end = _samples_to_start(_regionEnd ? _regionEnd : _file_samples);
            if (_bufferPosition1 < start || _bufferPosition1 >= end)
                return false;
        } else if (!_useDualPlaybackHead) {
            if (_playbackRate >= 0 ) {
                // forward playback ...
                if (looptype_none == _loopType) // ...not looping
				{
					if (_bufferPosition1 >=  _samples_to_start(_file_samples) )
						return false;
				}
				else // ... looping
				{
					if (_bufferPosition1 >=  _samples_to_start(_loop_finish) )
						return false;
				}
            } else if (_playbackRate < 0) {
                // reverse playback
                if (_play_start == play_start::play_start_sample) {
                    if (_bufferPosition1 < _header_offset)
                        return false;
                } else {
                    if (_bufferPosition1 < _samples_to_start(_loop_start)) 
                        return false;    
                }
            }
        }

        int16_t result = 0, resx = -1;
        if (!_useDualPlaybackHead || _crossfadeState == 0) {
			resx = _bufferPosition1+channel;
            result =  _getSourceBufferValue(_bufferPosition1, 0, channel);
        } else if (_crossfade == 0.0) {
            result =  _getSourceBufferValue(_bufferPosition2, 0, channel);
        } else{
            int result1 =  _getSourceBufferValue(_bufferPosition1, 0, channel);
            int result2 =  _getSourceBufferValue(_bufferPosition2, 0, channel);
            result = ((1.0 - _crossfade ) * result2) + ((_crossfade) * result1);
        }

        if (_loopType == looptype_none && !_useDualPlaybackHead && _playbackRate == 0.0) {
            *value = result;
            return true;
        }

        if (_interpolationType == ResampleInterpolationType::resampleinterpolation_linear) {
            double abs_remainder = fabs(_remainder);
            if (abs_remainder > 0.0) {

                if (_playbackRate > 0) {
                    if (_remainder - _playbackRate < 0.0){
                        // we crossed over a whole number, make sure we update the samples for interpolation
                        if (!_useDualPlaybackHead) {
                            if ( _numInterpolationPoints[channel] < 2 &&_playbackRate > 1.0 && _bufferPosition1 - _numChannels > _header_offset * 2 ) {
                                // need to update last sample
                                _interpolationPoints[channel][1].y = _getSourceBufferValue(_bufferPosition1, -1, channel);
                            }
                        }
						_addInterpolationPoint(channel,-resx,result);
                    }
                } 
                else if (_playbackRate < 0) {
                    if (_remainder - _playbackRate > 0.0){
                        // we crossed over a whole number, make sure we update the samples for interpolation
                        if (!_useDualPlaybackHead) {
                            if (_numInterpolationPoints[channel] < 2  && _playbackRate < -1.0) {
                                // need to update last sample
                                _interpolationPoints[channel][1].y = _getSourceBufferValue(_bufferPosition1, 1, channel);
                            }
                        }
						_addInterpolationPoint(channel,-resx,result);
                    }
                }

                if (_numInterpolationPoints[channel] > 1) {
                    result = abs_remainder * _interpolationPoints[channel][1].y + (1.0 - abs_remainder) * _interpolationPoints[channel][0].y;
                }
            } else {
				_addInterpolationPoint(channel,-resx,result);				
                result =_interpolationPoints[channel][0].y;
            }
        } 
        else if (_interpolationType == ResampleInterpolationType::resampleinterpolation_quadratic) {
            double abs_remainder = fabs(_remainder);
            if (true || abs_remainder > 0.0) {
                if (_playbackRate > 0) {                
                    if (_remainder - _playbackRate < 0.0){
                        // we crossed over a whole number, make sure we update the samples for interpolation
                        int numberOfSamplesToUpdate = - floor(_remainder - _playbackRate);
                        if (numberOfSamplesToUpdate > 4) 
                            numberOfSamplesToUpdate = 4; // if playbackrate > 4, only need to pop last 4 samples
                        for (int i=numberOfSamplesToUpdate; i > 0; i--) {
							int16_t y = _getSourceBufferValue(_bufferPosition1, 1-i, channel);
							
							if (_useDualPlaybackHead && 0 != _crossfadeState)
								y = y * _crossfade
									+ _getSourceBufferValue(_bufferPosition2, _loopType == loop_type::looptype_pingpong?(i-1):(1-i), channel) * (1.0 - _crossfade);
									
							_addInterpolationPoint(channel,_bufferPosition1 + (1-i)*_numChannels+channel,y);
							
                            }
                        }
                } 
                else if (_playbackRate < 0) {                
                    if (_remainder - _playbackRate > 0.0){
                        // we crossed over a whole number, make sure we update the samples for interpolation
                        int numberOfSamplesToUpdate =  ceil(_remainder - _playbackRate);
                        if (numberOfSamplesToUpdate > 4) 
                            numberOfSamplesToUpdate = 4; // if playbackrate > 4, only need to pop last 4 samples
                        for (int i=numberOfSamplesToUpdate; i > 0; i--) {
							int16_t y = _getSourceBufferValue(_bufferPosition1, i-1, channel);
							
							if (_useDualPlaybackHead && 0 != _crossfadeState)
								y = y * _crossfade
									+ _getSourceBufferValue(_bufferPosition2, _loopType == loop_type::looptype_pingpong?(1-i):(i-1), channel) * (1.0 - _crossfade);
									
							_addInterpolationPoint(channel,_bufferPosition1 + (i-1)*_numChannels+channel,y);
                            }
                        }
                    }
                
                if (_numInterpolationPoints[channel] >= 4) {
                    //int16_t interpolation = interpolate(_interpolationPoints, 1.0 + abs_remainder, 4);
                    int16_t interpolation 
                        = fastinterpolate(
                            _interpolationPoints[channel][0].y, 
                            _interpolationPoints[channel][1].y, 
                            _interpolationPoints[channel][2].y, 
                            _interpolationPoints[channel][3].y, 
                            1.0 + abs_remainder); 
                    result = interpolation;
                    //Serial.printf("[%f]\n", interpolation);
                } else 
                    result = 0;
            } else {
                int numberOfSamplesToUpdate = (_playbackRate < 0.0)? ceil(_playbackRate) : floor(_playbackRate);
                if (numberOfSamplesToUpdate > 4) 
                    numberOfSamplesToUpdate = 4; // if playbackrate > 4, only need to pop last 4 samples
                for (int i=numberOfSamplesToUpdate; i > 0; i--) {
					_addInterpolationPoint(channel,-resx,result);
                }

                if (_numInterpolationPoints[channel] < 4) {
                    _numInterpolationPoints[channel]++;
                    result = 0;
                } else 
                    result = _interpolationPoints[channel][1].y;
                //Serial.printf("%f\n", result);
            }
        }
  
        *value = result;

        return true;
    }

public:	
    void setPlaybackRate(double f) {
        const double rate = f * _file_sample_rate / AUDIO_SAMPLE_RATE_EXACT;
        if (!isfinite(rate) || fabs(rate) > 64.0) return;

        // Change direction without moving the playhead.
        if (_loopType == looptype_none && !_useDualPlaybackHead) {
            _requestedRate = float(rate);
            return;
        }
        _playbackRate = rate;
        _requestedRate = float(rate);
        if (!_file_samples) return;
        if (!_useDualPlaybackHead) {
            if (f < 0.0) {
                if  (_bufferPosition1 <= _header_offset) {
                    if (_play_start == play_start::play_start_sample)
                        _bufferPosition1 = _samples_to_start(_file_samples - 1);
                    else
                        _bufferPosition1 = _samples_to_start(_loop_finish - 1);
                } 
            } else {
                if (f >= 0.0 && _bufferPosition1 < _header_offset) {
                    if (_play_start == play_start::play_start_sample) 
                        _bufferPosition1 = _samples_to_start(0);
                    else
                        _bufferPosition1 = _samples_to_start(_loop_start);
                }
            }
        } else { 
            // _useDualPlaybackHead == true 
            if (_crossfade == 0.0) {
                if (f < 0.0) { 
                    if( _bufferPosition1 <= _header_offset) {
                        if (_play_start == play_start::play_start_sample)
                            _bufferPosition1 = _samples_to_start(_file_samples - 1);
                        else
                            _bufferPosition1 = _samples_to_start(_loop_finish - 1);
                    }
                } else {
                    if (f >= 0.0 && _bufferPosition1 < _header_offset) {
                        _bufferPosition1 = _header_offset;
                    }
                }
            }
        }
    }

    float playbackRate() {
        return (_loopType == looptype_none && !_useDualPlaybackHead)
            ? _requestedRate : _playbackRate;
    }

    void loop(uint32_t numSamples) {
        int bufferPosition = ((_crossfade < 1.0)? _bufferPosition1 : _bufferPosition2) - _header_offset;
        _loop_start = bufferPosition / _numChannels;
        _loop_finish = bufferPosition / _numChannels + numSamples;
        _loopType = loop_type::looptype_repeat;
    }

    void setLoopType(loop_type loopType)
    {
		if (nullptr != _sourceBuffer)
			_sourceBuffer->setLoopType(loopType);
        _loopType = loopType;
    }

    loop_type getLoopType() {
        return _loopType;    
    }

    bool available(void) {
        return (_play_state != STOPPED && _file_samples > 0);
    }

    void retrigger(void) {
        retrig_process();
    }
    bool reload(void) {
        if (nullptr != _sourceBuffer)
          return _sourceBuffer->preLoadBuffers(_bufferPosition1, _bufferInPSRAM,
                                               _playbackRate >= 0.0f, _streamRegion);
        return false;
    }
    void reset(void) {
        if (_file_samples == 0) return;
        stop();
        _remainder = 0.0;
        _lastDirection = 0;
        if (_loopType == looptype_none && !_useDualPlaybackHead)
            _playbackRate = _requestedRate;

        if (_interpolationType != ResampleInterpolationType::resampleinterpolation_none) {
            initializeInterpolationPoints();
        }

        for (size_t i=0;i<MAX_CHANNELS;i++)
            _numInterpolationPoints[i] = 0;

        if (_loopType == looptype_none && !_useDualPlaybackHead) {
            uint32_t frame = 0;
            switch (_play_start) {
                case play_start_sample:
                    frame = _playbackRate < 0.0 ? _file_samples - 1 : 0;
                    break;
                case play_start_loop:
                    frame = _loop_start;
                    break;
                case play_start_arbitrary:
                    frame = _playback_start;
                    break;
            }
            if (_regionEnd) frame = _playbackRate < 0.0 ? _regionEnd - 1 : _regionStart;
            if (frame >= _file_samples) frame = _file_samples - 1;
            _bufferPosition1 = _samples_to_start(frame);
        }
        else if (_playbackRate >= 0.0)
        {
            // forward playback - set _file_offset to
            switch (_play_start)
            {
                case play_start::play_start_sample: // first audio block in file
                    _bufferPosition1 = _samples_to_start(0);
                    break;
                case play_start::play_start_loop:   // loop start
                    _bufferPosition1 = _samples_to_start(_loop_start);
                    break;
                case play_start::play_start_arbitrary: // user-defined position
                    _bufferPosition1 = _samples_to_start(_playback_start);
                    break;
            }
        }
        else
        {
            // reverse playback - forward _file_offset to last audio block in file
			switch (_play_start)
			{
				case play_start::play_start_sample:
					_bufferPosition1 = _file_size/2 - _numChannels;
					break;
				case play_start::play_start_loop:
					_bufferPosition1 = _samples_to_start(_loop_finish - _numChannels);
					break;
				case play_start::play_start_arbitrary: // user-defined position
					_bufferPosition1 = _samples_to_start(_playback_start);
					break;
			}
        }

        if (_streamRegion && _regionEnd)
            _regionPosition = _playbackRate < 0.0 ? _regionEnd - _regionStart - 1.0 : 0.0;

        if (reload())
            _play_state = PAUSED;

        _crossfade = 0.0;
        _crossfadeState = 0;
    }

	// This only works once we know how many channels we have, 
	// i.e. NOT before playback has been triggered and we have a file
	uint32_t _samples_to_start(uint32_t samples)
	{
		return _header_offset + (samples * _numChannels);
	}

    void setLoopStart(uint32_t loop_start) {
        _loop_start = loop_start;
		if (nullptr != _sourceBuffer)
			_sourceBuffer->setLoopStart(_samples_to_start(_loop_start));
    }

    void setLoopFinish(uint32_t loop_finish) {
        // sample number, (NOT byte number)
        _loop_finish = loop_finish;
		if (nullptr != _sourceBuffer)
			_sourceBuffer->setLoopFinish(_samples_to_start(_loop_finish));
    }

    void setUseDualPlaybackHead(bool useDualPlaybackHead) {
        _useDualPlaybackHead = useDualPlaybackHead;
    }

    void setCrossfadeDurationInSamples(unsigned int crossfadeDurationInSamples) {
        _crossfadeDurationInSamples = crossfadeDurationInSamples;
    }

    void setInterpolationType(ResampleInterpolationType interpolationType) {
        if (interpolationType != _interpolationType) {
            _interpolationType = interpolationType;
            initializeInterpolationPoints();
        }
    }

    int16_t getNumChannels() {
        return _numChannels;
    }

    void setNumChannels(uint16_t numChannels) {
        if (numChannels != _numChannels) {
            _numChannels = numChannels;
            initializeInterpolationPoints();
        }
    }

    void setHeaderSizeInBytes(uint32_t headerSizeInBytes) {
        _header_offset = headerSizeInBytes / 2;
    }

    // Region endpoints are sample frames, with an exclusive end. Set while stopped.
    // Region playback uses the existing non-looping reader and buffer window.
    bool setPlaybackRegion(uint32_t start, uint32_t end) {
        if (!_file_samples || start >= end || end > _file_samples ||
            _loopType != looptype_none || _useDualPlaybackHead) return false;
        _regionStart = start;
        _regionEnd = end;
        _regionFadeOut.store(0);
        return true;
    }

    // Cache the incoming edge once while stopped. Only SD readers opt in.
    // Repeat and retrigger share this cache; a failure uses the regular fades.
    void prepareRegionCrossfade(bool enable, bool repeat = true) {
        releaseRegionCrossfade();
        if (!enable || !_regionEnd || !_regionFadeFrames.load() ||
            _numChannels <= 0 || size_t(_numChannels) > MAX_CHANNELS) return;
        const uint32_t length = _regionEnd - _regionStart;
        if (length < 4) return;
        const uint32_t frames = length < 4096 ? length : 4096;
        const size_t words = size_t(frames) * _numChannels;
        if (!playbackRAM2Available(words * sizeof(int16_t))) return;
        _regionCache = new (std::nothrow) int16_t[words];
        if (!_regionCache) return;
        _regionCacheReverse = _requestedRate < 0.0;
        _regionCacheStart = _regionCacheReverse ? _regionEnd - frames : _regionStart;
        if (!readRegionCache(_samples_to_start(_regionCacheStart), _regionCache, words)) {
            releaseRegionCrossfade();
            return;
        }
        _regionCacheFrames = frames;
        _regionPosition = _regionCacheReverse ? length - 1.0 : 0.0;
        _regionRepeat.store(repeat);
    }

    void releaseRegionCrossfade() {
        delete[] _regionCache;
        _regionCache = nullptr;
        _regionCacheFrames = 0;
        _regionRepeat.store(false);
        _regionInSeam = false;
        _regionOverlap = 0.0;
        _regionFirstPass = true;
        _regionExit = _regionSlew = _regionRetrigRemaining = 0;
        for (size_t ch = 0; ch < MAX_CHANNELS; ++ch) _regionLast[ch] = 0;
    }

    // Called with the audio update interrupt suspended. No SD access,
    // allocation or waiting: the incoming head is already cached.
    bool crossfadeRegionRetrigger(float rate, uint32_t frames) {
        if (!_regionCacheFrames || !isPlaying() || !_regionFadeFrames.load() ||
            _regionFadeOut.load() || !isfinite(rate) || rate == 0.0f) return false;
        const bool reverse = rate < 0.0f;
        if (reverse != _regionCacheReverse || (reverse ? _lastDirection > 0 : _lastDirection < 0))
            return false;

        const uint32_t length = _regionEnd - _regionStart;
        const double speed = fabs(rate);
        const double travel = reverse ? length - 1.0 - _regionPosition : _regionPosition;
        if (travel < 0.0 || travel >= length) return false;
        const uint32_t usable = _regionCacheFrames == length
            ? _regionCacheFrames : _regionCacheFrames - 2048;
        if (usable <= 2) return false;
        // Same cache safety margin as the loop seam. Never run the new head
        // past the cached edge, even at high rates or in a short region.
        frames = uint32_t(fmin(double(frames),
            fmin((length - 1) * 0.5, usable - 2.0) / speed));
        if (frames < 2) return false;

        // An interrupted overlap cannot be represented by a single old head.
        // Start from the last audible frame instead of jumping to either head.
        _regionRetrigHold = _regionRetrigRemaining || _regionInSeam ||
                            _regionSlew || _regionExit || length - travel < 2.0 * speed;
        if (_regionRetrigHold) {
            for (int ch = 0; ch < _numChannels; ++ch)
                _regionRetrigFrom[ch] = _regionLast[ch];
        } else {
            frames = uint32_t(fmin(double(frames), ceil((length - travel) / speed)));
        }

        _regionRetrigCorrectionFrames = frames - 1;
        const uint32_t correctionLimit = uint32_t(AUDIO_SAMPLE_RATE_EXACT * 0.002f);
        if (_regionRetrigCorrectionFrames > correctionLimit)
            _regionRetrigCorrectionFrames = correctionLimit;
        _regionRetrigRate = rate;
        _regionRetrigPosition = reverse ? length - 1.0 : 0.0;
        _regionRetrigTotal = _regionRetrigRemaining = frames;
        _regionInSeam = false;
        _regionOverlap = 0.0;
        _regionSlew = _regionExit = 0;
        return true;
    }

    void setRegionRepeatEnabled(bool enabled) { _regionRepeat.store(enabled); }
    bool hasRegionCrossfade() const { return _regionCacheFrames != 0; }

    uint32_t getFileFrames() const { return _file_samples; }
    // Opt in while stopped. No cache, no reader-side gain or loop seam.
    void setStreamingRegion(bool enabled) { _streamRegion = enabled; }

    uint32_t remainingRegionFrames(float rate) const {
        if (!_regionEnd || _regionPosition < 0.0 ||
            _regionPosition >= _regionEnd - _regionStart) return 0;
        const double step = float(double(rate) * _file_sample_rate / AUDIO_SAMPLE_RATE_EXACT);
        if (!step) return UINT32_MAX;
        const double n = step < 0.0
            ? floor(_regionPosition / -step) + 1.0
            : ceil((_regionEnd - _regionStart - _regionPosition) / step);
        return n >= UINT32_MAX ? UINT32_MAX : uint32_t(n);
    }

    uint32_t regionDurationFrames(float rate) const {
        const double speed = fabs(float(double(rate) * _file_sample_rate / AUDIO_SAMPLE_RATE_EXACT));
        if (!speed) return UINT32_MAX;
        const double length = _regionEnd - _regionStart;
        const double n = rate < 0.0 ? floor((length - 1.0) / speed) + 1.0
                                    : ceil(length / speed);
        return n >= UINT32_MAX ? UINT32_MAX : uint32_t(n);
    }

    bool hasPlaybackRegion() const { return _regionEnd != 0; }
    void setRegionFadeFrames(uint32_t frames) { _regionFadeFrames.store(frames); }
    bool hasRegionFade() const { return _regionEnd && (_regionFadeFrames.load() || _regionFadeOut.load()); }
    void fadeOutRegion(uint16_t frames) {
        if (_regionEnd && frames)
            _regionFadeOut.store((uint32_t(frames) << 16) | frames);
    }
    bool regionFadeOutComplete() const {
        const uint32_t state = _regionFadeOut.load();
        return state && !(state & 0xffffu);
    }
    void pauseRegion() { _play_state = PAUSED; }

    void setBeatStart(uint16_t beatnum) {
        if (!beatnum || !(_tempo_bpm > 0.0f) || !_file_samples) {
          _play_start = play_start::play_start_sample;
          _playback_start = 0;
          return;
        }
        const double frame = double(_file_sample_rate) * 60 * beatnum / _tempo_bpm;
        _play_start = play_start::play_start_arbitrary;
        _playback_start = frame >= _file_samples ? _file_samples - 1 : uint32_t(frame);
    }

    void setPlayStart(play_start start, uint32_t playback_start) {
        _play_start = start;
        _playback_start = playback_start;
    }

    uint32_t positionMillis()
    {
        if (_file_size == 0) return 0;
        return ((uint64_t)getPosition() * B2M() * 2) >> 32;
    }
    uint32_t lengthMillis()
    {
        return ((uint64_t)_file_samples * B2M() * 2) >> 32;
    }

    uint32_t getPosition() {
        if (_numChannels <= 0 || !_file_samples) return 0;
        const uint32_t position = (_crossfade < 0.5) ? _bufferPosition1 : _bufferPosition2;
        if (position < _header_offset || position == UINT32_MAX) return 0;
        const uint32_t frame = (position - _header_offset) / _numChannels;
        return frame > _file_samples ? _file_samples : frame;
    }
    int getBufferPosition1() {
        return _bufferPosition1;
    }

    int getBufferPosition2() {
        return _bufferPosition2;
    }

    double getCrossfade() {
        return _crossfade;
    }

    bool getUseDualPlaybackHead(){
        return _useDualPlaybackHead;
    }

    unsigned int getCrossfadeDurationInSamples() {
        return _crossfadeDurationInSamples;
    } 

    uint32_t getLoopStart() {
        return  _loop_start;// / _numChannels - _header_offset;
    }

    uint32_t getLoopFinish() {
        return  _loop_finish;// / _numChannels - _header_offset;
    }

    void setBufferInPSRAM(bool flag){
        _bufferInPSRAM = flag;
    }

    bool getBufferInPSRAM(){
        return _bufferInPSRAM;
    }

    float getBPM() {
      return _tempo_bpm;
    }

    void matchTempo(float target) {
      if (_tempo_bpm > 0.0 && millis() > stall_time)
        setPlaybackRate(target / _tempo_bpm);
    }
    void syncTrig() {
      if (isPlaying() && _tempo_bpm > 0.0 && _playbackRate > 0.0) {
        const int samples_per_beat = _file_sample_rate * 60 / _tempo_bpm;
        const int pos = getPosition() - ((_play_start == play_start::play_start_loop) * getLoopStart());
        int diff = pos % samples_per_beat;

        if (diff > samples_per_beat/2) {
            // closest beat is the next one
            diff -= samples_per_beat; // this should be negative
        }

        // don't act on sufficiently small drift... 200 samples == 4.5ms
        if (abs(diff) < 200) return;

        if (diff < 0) {
            // jump forward
            _bufferPosition1 -= (diff * 2 * _numChannels);
        } else {
            // closest beat is the previous one - we need to stall
            stall_time = millis() + uint32_t(diff * 1000 / (_playbackRate * _file_sample_rate));
            setPlaybackRate(0.0);
        }
      }
    }

protected:
    volatile PlayState _play_state = STOPPED;
    PlaybackLoadError _loadError = PlaybackLoadError::None;

    uint32_t _file_size = 0;
    uint32_t _header_offset = 0; // == (header size in bytes ) / 2

    uint32_t stall_time = 0;
    float _tempo_bpm = 0.0;
    double _playbackRate = 1.0;
    volatile float _requestedRate = 1.0f;
    int8_t _lastDirection = 0;
    double _remainder = 0.0;
    loop_type _loopType = loop_type::looptype_none;
    play_start _play_start = play_start::play_start_sample;
    uint32_t _bufferPosition1 = 0;
    uint32_t _bufferPosition2 = 0;
    double _crossfade = 0.0;
    bool _useDualPlaybackHead = false;
    unsigned int _crossfadeDurationInSamples = 256; 
    int _crossfadeState = 0;
    uint32_t _playback_start = 0;
    uint32_t _loop_start = 0;
    uint32_t _loop_finish = 0;
    uint32_t _file_samples = 0;
    uint32_t _regionStart = 0, _regionEnd = 0;
    std::atomic<uint32_t> _regionFadeFrames{0};
    // Upper half is total frames, lower half is remaining frames.
    std::atomic<uint32_t> _regionFadeOut{0};
    int _file_sample_rate = AUDIO_SAMPLE_RATE_EXACT;
    int16_t _numChannels = -1;
    char *_filename = nullptr;
    TArray *_sourceBuffer = nullptr;
	bool _bufferInPSRAM = false;

    ResampleInterpolationType _interpolationType = ResampleInterpolationType::resampleinterpolation_none;
    static const size_t MAX_CHANNELS = 8;
    int16_t* _regionCache = nullptr;
    uint32_t _regionCacheStart = 0, _regionCacheFrames = 0;
    std::atomic<bool> _regionRepeat{false};
    bool _regionCacheReverse = false, _regionInSeam = false, _regionFirstPass = true;
    bool _streamRegion = false;
    double _regionPosition = 0.0, _regionOverlap = 0.0;
    uint32_t _regionExit = 0, _regionExitTotal = 0;
    uint32_t _regionSlew = 0, _regionSlewTotal = 0;
    uint32_t _regionRetrigRemaining = 0, _regionRetrigTotal = 0;
    double _regionRetrigPosition = 0.0, _regionRetrigRate = 1.0;
    bool _regionRetrigHold = false;
    uint32_t _regionRetrigCorrectionFrames = 1;
    float _regionRetrigCorrection[MAX_CHANNELS] = {};
    int16_t _regionLast[MAX_CHANNELS] = {}, _regionSlewFrom[MAX_CHANNELS] = {};
    int16_t _regionRetrigFrom[MAX_CHANNELS] = {};
    unsigned int _numInterpolationPoints[MAX_CHANNELS] = {0};
    InterpolationData _interpolationPoints[MAX_CHANNELS][4] = {0};
    
    void initializeInterpolationPoints(void) {}
	
    int16_t _getSourceBufferValue(int pos, int offset, uint16_t channel)
    {
        const int64_t index = int64_t(pos) + int64_t(offset) * _numChannels + channel;
        const uint32_t start = _regionEnd ? _samples_to_start(_regionStart) : _header_offset;
        const uint32_t end = _samples_to_start(_regionEnd ? _regionEnd : _file_samples);
        if (index < int64_t(start) || index >= int64_t(end)) return 0;
        return getSourceBufferValue(index);
    }

	void _addInterpolationPoint(uint16_t channel, uint32_t x, int16_t y)
	{
		switch (_interpolationType)
		{
			default:
				break;
				
			case resampleinterpolation_linear:
				_interpolationPoints[channel][0] = _interpolationPoints[channel][1];
				_interpolationPoints[channel][1].x = x;
				_interpolationPoints[channel][1].y = y;
				if (_numInterpolationPoints[channel] < 2) _numInterpolationPoints[channel]++;
				break;
				
			case resampleinterpolation_quadratic:
				_interpolationPoints[channel][0] = _interpolationPoints[channel][1];
				_interpolationPoints[channel][1] = _interpolationPoints[channel][2];
				_interpolationPoints[channel][2] = _interpolationPoints[channel][3];
				_interpolationPoints[channel][3].x = x;
				_interpolationPoints[channel][3].y = y;
				if (_numInterpolationPoints[channel] < 4) _numInterpolationPoints[channel]++;
				break;
		}
	}

};

// Explicitly specialize some instantiations of functions where
// they need to be different for the supplied type. e.g. it makes
// no sense to track buffer statuses for an in-memory "file".
template<>
inline void ResamplingReader<short int,File>::resetStatus(void) {}
template<>
inline void ResamplingReader<short int,File>::getStatus(char* buf) { strcpy(buf,"int[]"); }
template<>
inline void ResamplingReader<short int,File>::triggerReload(void) {}
template<>
inline bool ResamplingReader<short int,File>::reload(void) { return true; }
template<>
inline void ResamplingReader<short int,File>::setLoopType(loop_type loopType) { _loopType = loopType; }
template<>
inline void ResamplingReader<short int,File>::setLoopStart(uint32_t loop_start) { _loop_start = loop_start; }
template<>
inline void ResamplingReader<short int,File>::setLoopFinish(uint32_t loop_finish) { _loop_finish = loop_finish; }
template<>
inline size_t ResamplingReader<short int,File>::preLoadBuffers(int , bool , bool) {return 0;}
}

#endif //TEENSYAUDIOLIBRARY_RESAMPLINGREADER_H
