//
// Created by Nicholas Newdigate on 10/02/2019.
//

#ifndef TEENSYAUDIOLIBRARY_RESAMPLINGSDREADER_H
#define TEENSYAUDIOLIBRARY_RESAMPLINGSDREADER_H

#include "SD.h"
#include <cstdint>
#include "spi_interrupt.h"
#include "loop_type.h"
#include "interpolation.h"
#include "IndexableSDFile.h"
#include "ResamplingReader.h"

namespace newdigate {

static constexpr size_t BUFFER_SIZE_SD = 2048;
static constexpr size_t BUFFER_COUNT_SD = 7;

class ResamplingSdReader : public ResamplingReader< IndexableSDFile<BUFFER_SIZE_SD, BUFFER_COUNT_SD>, File > {
    using Buffer = IndexableSDFile<BUFFER_SIZE_SD, BUFFER_COUNT_SD>;
public:
    ResamplingSdReader(SDClass &sd = SD) : 
        ResamplingReader(),
        _sd(sd)
    {
    }
    
    virtual ~ResamplingSdReader() {
    }

    // A cold file change need not free and allocate the seven SD blocks.
    // Only the inactive region head is allowed to use this entry point.
    bool playRegionFile(const char* path, bool preload) {
        stop();
        reusableBuffer = _sourceBuffer;
        _sourceBuffer = nullptr;
        if (reusableBuffer) reusableBuffer->detachFile();
        const bool ok = play(path, true, 0, true, preload);
        // If the name allocation failed before createSourceBuffer() could
        // take ownership, release the old cache and try the normal path.
        const bool retry = !ok && reusableBuffer && getLoadError() == PlaybackLoadError::NoRam;
        delete reusableBuffer;
        reusableBuffer = nullptr;
        return retry ? play(path, true, 0, true, preload) : ok;
    }

    // Used only while preparing an inactive region reader.
    void setLoadProgress(void (*callback)(void*), void* context) {
        _loadProgress = callback;
        _loadContext = context;
        if (_sourceBuffer) _sourceBuffer->setPreloadProgress(callback, context);
    }

    void fileLoadProgress() override {
        if (_loadProgress) _loadProgress(_loadContext);
    }

    PlaybackLoadError getPreloadError() const {
        return _sourceBuffer ? _sourceBuffer->getPreloadError() : PlaybackLoadError::FileIO;
    }

    int16_t getSourceBufferValue(long index) override {
        return (_sourceBuffer == nullptr)
					?0
					:(*_sourceBuffer)[index];
    }

    bool readRegionCache(uint32_t firstWord, int16_t* data, size_t words) override {
        return _sourceBuffer && _sourceBuffer->readRegionWords(firstWord, data, words);
    }

    File open(char *filename) override {
        return _sd.open(filename);
    }

    void close(void) override
    {
        stop();
        releaseRegionCrossfade();
        _file_samples = 0;

        if (_sourceBuffer != nullptr) {
            _sourceBuffer->close();
            delete _sourceBuffer;
            _sourceBuffer = nullptr;
        }
		
        if (_filename != nullptr) {
            delete [] _filename;
            _filename = nullptr;
        }
    }
    void retrig_process(void) override {
        if (_loopType == looptype_none && !_useDualPlaybackHead) {
            reset();
            if (available()) _play_state = PLAYING;
            return;
        }
        switch (_play_start)
        {
            case play_start::play_start_sample: // first audio block in file
                _bufferPosition1 = _samples_to_start(0);
                break;
            case play_start::play_start_loop:   // loop start
                //Serial.printf("Retriggering loop, pos: %u", _loop_start);
                _bufferPosition1 = _samples_to_start(_loop_start);
                break;
            case play_start::play_start_arbitrary: // user-defined position
                _bufferPosition1 = _samples_to_start(_playback_start);
                break;
        }
        if (reload())
          _play_state = PLAYING;
    }

    IndexableSDFile<BUFFER_SIZE_SD, BUFFER_COUNT_SD>* createSourceBuffer() override {
        File f = open(_filename);
        if (!playbackRAM2Available(sizeof(Buffer))) return nullptr;
        auto* buffer = new (std::nothrow) Buffer(_filename, _sd, f);
        if (buffer) buffer->setPreloadProgress(_loadProgress, _loadContext);
        return buffer;
    }

    IndexableSDFile<BUFFER_SIZE_SD, BUFFER_COUNT_SD>* createSourceBuffer(File& file) override {
        if (reusableBuffer) {
            Buffer* buffer = reusableBuffer;
            reusableBuffer = nullptr;
            buffer->attachFile(file);
            buffer->setPreloadProgress(_loadProgress, _loadContext);
            return buffer;
        }
        if (!playbackRAM2Available(sizeof(Buffer))) return nullptr;
        auto* buffer = new (std::nothrow) Buffer(_filename, _sd, file);
        if (buffer) buffer->setPreloadProgress(_loadProgress, _loadContext);
        return buffer;
    }

protected:    
     Buffer* reusableBuffer = nullptr;
     SDClass &_sd;
     void (*_loadProgress)(void*) = nullptr;
     void* _loadContext = nullptr;
};

}

#endif //TEENSYAUDIOLIBRARY_RESAMPLINGSDREADER_H
