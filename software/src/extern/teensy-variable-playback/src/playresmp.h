#ifndef TEENSY_RESAMPLING_SDREADER_PLAYRESMP_H
#define TEENSY_RESAMPLING_SDREADER_PLAYRESMP_H

#include "Arduino.h"
#include <atomic>
#include "Audio.h"
#include "loop_type.h"
#include "PlaybackLoadError.h"
#include "AudioEventResponder.h"

extern void readerClose(void);

template <class TResamplingReader>
class AudioPlayResmp : public AudioStream, public newdigate::AudioEventResponder
{
    enum {evNothing,evReload,evPause,evClose};
    public:
        AudioPlayResmp(): AudioStream(0, NULL), reader(nullptr)
        {
        }

        virtual ~AudioPlayResmp() {
        }

		static void event_response(EventResponderRef evRef)
		{
			AudioPlayResmp<TResamplingReader>* player = (AudioPlayResmp*) evRef.getData();
			TResamplingReader* reader = (TResamplingReader*) player->reader;
			int status = evRef.getStatus();
			
			disableResponse();
			if (nullptr != reader)
				switch (status)
				{
					case evReload:
						reader->triggerReload();
						break;
						
                    case evPause:
                        reader->stop();
                        // Region playback resumes explicitly in the applet's mainloop.
                        if (reader->hasPlaybackRegion()) reader->pauseRegion();
                        else reader->reset();
                        break;

					case evClose:
						reader->close();
						break;
				}
			enableResponse();
		}
		
        void begin(void)
        {
            reader->begin();
        }

        bool playRaw(const char *filename, uint16_t numChannels)
        {
			disableResponse();
            stop();
			if (getForceResponse())
				attachPolled(event_response);
			else
				attach(event_response);
			updateResponse();
            bool result = reader->play(filename, false, numChannels);
			enableResponse();
			return result;
        }

        newdigate::PlaybackLoadError getLoadError() const {
            return reader->getLoadError();
        }

        bool playWav(const char *filename)
        {
			disableResponse();
            stop();
			if (getForceResponse())
				attachPolled(event_response);
			else
				attach(event_response);
			updateResponse();
            bool result = reader->play(filename, true, 0);
			enableResponse();
			return result;
        }
        
        bool playRaw(int16_t *data, uint32_t numSamples, uint16_t numChannels)
        {
            stop();
            return reader->playRaw(data, numSamples, numChannels);
        }

        bool playRaw(const unsigned int *data, uint32_t numSamples, uint16_t numChannels) 
        {
            return playRaw((int16_t *) data, numSamples, numChannels);
        }

        bool playWav(int16_t *data, uint32_t fileSize)
        {
            stop();
            return reader->playWav(data, fileSize);
        }

        bool playWav(const unsigned int *data, uint32_t fileSize) {
            return playWav((int16_t *) data, fileSize);
        }

        bool playWav(int16_t *data)
        {
            stop();
            return reader->playWav(data);
        }

        void setPlaybackRate(float f) {
            reader->setPlaybackRate(f);
        }
        void matchTempo(float tempo) {
            reader->matchTempo(tempo);
        }
        float getBPM() {
            return reader->getBPM();
        }
        void syncTrig() {
            // used to nudge the grid to align with a pulse
            reader->syncTrig();
        }

        void setLoopType(loop_type t) {
            reader->setLoopType(t);
        }

        loop_type getLoopType(void) {
            return reader->getLoopType();
        }

        void setBeatStart(uint16_t beatnum) {
            reader->setBeatStart(beatnum);
        }
        void setLoopStart(uint32_t loop_start) {
            reader->setLoopStart(loop_start);
        }

        void setLoopFinish(uint32_t loop_finish) {
            reader->setLoopFinish(loop_finish);
        }

        void setUseDualPlaybackHead(bool useDualPlaybackHead) {
            reader->setUseDualPlaybackHead(useDualPlaybackHead);
        }

        void setCrossfadeDurationInSamples(unsigned int crossfadeDurationInSamples) {
            reader->setCrossfadeDurationInSamples(crossfadeDurationInSamples);
        }

        void setPlayStart(play_start start, uint32_t playback_start = 0) {
            reader->setPlayStart(start, playback_start);
        }

        void enableInterpolation(bool enable) {
            if (enable)
                reader->setInterpolationType(ResampleInterpolationType::resampleinterpolation_quadratic);
            else 
                reader->setInterpolationType(ResampleInterpolationType::resampleinterpolation_none);
        }

        bool isPlaying(void) {
            return reader->isPlaying();
        }

        bool getBufferInPSRAM(void) {
            return reader->getBufferInPSRAM();
        }

        void setBufferInPSRAM(bool flag) {
            reader->setBufferInPSRAM(flag);
        }

        bool available() { return reader->available(); }
        void play() {
            if (reader->available()) {
                disableResponse();
                reader->play();
                enableResponse();
            }
        }
        void stop() {
			disableResponse();
			clearEvent();
            reader->stop();
            reader->releaseRegionCrossfade();
            reader->reset();
			enableResponse();
        }
        // Release SD buffers on applet unload to recover RAM2
        // when switching applets or presets.
        void close() {
            disableResponse();
            clearEvent();
            if (reader) reader->close();
            enableResponse();
        }
        void pause(void) {
            triggerEvent(evPause, reader);
        }
        void reset() {
            reader->reset();
        }

        size_t getBufferSize(void) { return reader->getBufferSize(); }
        void getStatus(char* buf)  { return reader->getStatus(buf); }
        void triggerReload()  { return reader->triggerReload(this); }
        void retrigger() {
            disableResponse();
            reader->stop();
            clearEvent();
            reader->retrigger();
            enableResponse();
        }

        uint32_t getFileFrames() const { return reader->getFileFrames(); }
        void setRegionFadeFrames(uint32_t frames) { reader->setRegionFadeFrames(frames); }
        void fadeOutRegion(uint16_t frames) { reader->fadeOutRegion(frames); }
        bool regionFadeOutComplete() const { return reader->regionFadeOutComplete(); }

        void setRegionRepeatEnabled(bool enabled) { reader->setRegionRepeatEnabled(enabled); }
        bool hasRegionCrossfade() const { return reader->hasRegionCrossfade(); }

        bool crossfadeRegionRetrigger(float rate, uint32_t frames) {
            const bool intEnabled = NVIC_IS_ENABLED(IRQ_SOFTWARE) != 0;
            AudioNoInterrupts();
            const bool started = reader->crossfadeRegionRetrigger(rate, frames);
            if (intEnabled) AudioInterrupts();
            return started;
        }

        bool playRegion(uint32_t start, uint32_t end, float rate,
                        bool crossfade = false, bool repeat = true) {
            disableResponse();
            reader->stop();
            clearEvent();
            const bool valid = reader->setPlaybackRegion(start, end);
            if (valid) {
                reader->setPlaybackRate(rate);
                reader->prepareRegionCrossfade(crossfade, repeat);
                reader->retrigger();
            } else reader->releaseRegionCrossfade();
            enableResponse();
            return valid && reader->isPlaying();
        }

        enum EnvelopeStage : uint8_t { ENV_IDLE, ENV_ATTACK, ENV_SUSTAIN, ENV_RELEASE, ENV_RECOVER };
        void enableEnvelope(bool enabled) { envelopeEnabled = enabled; }
        void setEnvelopeGain(float gain) { gainTarget.store(gain); }
        EnvelopeStage envelopeStage() const { return envelopeState.load(); }
        void startEnvelope(uint32_t frames) { changeEnvelope(ENV_ATTACK, frames, true); }
        void releaseEnvelope(uint32_t frames) { changeEnvelope(ENV_RELEASE, frames, false); }
        void resumeEnvelope(uint32_t frames) {
            if (envelopeStage() == ENV_RELEASE || envelopeStage() == ENV_IDLE)
                changeEnvelope(ENV_RECOVER, frames, false);
        }
        void resetEnvelope() { changeEnvelope(ENV_IDLE, 0, true); }

        void update()
        {
			bool gotBlocks = true;
            int _numChannels = reader->getNumChannels();
            if (_numChannels == -1)
                return;

            unsigned int n;
            audio_block_t *blocks[_numChannels];
            int16_t *data[_numChannels];
            // only update if we're playing
            if (!reader->isPlaying()) return;

            // allocate the audio blocks to transmit
            for (int i=0; i < _numChannels; i++) {
                blocks[i] = allocate();
                if (blocks[i] == nullptr) 
					gotBlocks = false;
				else
					data[i] = blocks[i]->data;
            }

            if (gotBlocks) // enough blocks, do the transmit
            {
                if (reader->available()) {
                    // we can read more data from the file...
                    n = reader->read((void**)data, AUDIO_BLOCK_SAMPLES);
                    const bool regionFaded = reader->hasRegionFade();
                    if (envelopeEnabled) applyEnvelope(data, _numChannels, n);
                    for (int channel = 0; channel < _numChannels; channel++) {
                      if (n < AUDIO_BLOCK_SAMPLES) {
                        // end of file, fade out last block
                        size_t si; // sample index
                        for (si = 0; si < n; ++si) {
                          if (!regionFaded)
                              data[channel][si] = data[channel][si] * (n - si) / n;
                        }
                        // set remaining bytes of block to zero
                        while (si < AUDIO_BLOCK_SAMPLES) data[channel][si++] = 0;

                        // previously used this instead:
                        //memset(&data[channel][n], 0, (AUDIO_BLOCK_SAMPLES - n) * 2);
                        // I suspect it was being eaten by cache optimization or something?
                      }
                      transmit(blocks[channel], channel);
                    }

                    if (_numChannels == 1) {
                      transmit(blocks[0], 1);
                    }

                    if (AUDIO_BLOCK_SAMPLES == n) // got enough samples...
                      triggerEvent(evReload, this); // ...load more if needed
                    else
                      triggerEvent(evPause, this); // ...end of file, finish playing
                } else {
                    triggerEvent(evClose,this);
                }
            }

			// release all allocated blocks, even if there
			// weren't enough and we couldn't transmit
            for (int channel=0; channel < _numChannels; channel++) 
			{
				if (nullptr != blocks[channel]) // only release if allocated!
					release(blocks[channel]);
            }
        }
		
        uint32_t positionMillis()
        {
            return reader->positionMillis();
        }

        uint32_t lengthMillis()
        {
            return reader->lengthMillis();
        }

        double getCrossFade() {
            return reader->getCrossfade();
        }

        int getPosition() {
            return reader->getPosition();
        }
        int getBufferPosition1() {
            return reader->getBufferPosition1();
        }

        int getBufferPosition2() {
            return reader->getBufferPosition2();
        }

        bool getUseDualPlaybackHead() {
            return reader->getUseDualPlaybackHead();
        }

        int32_t getLoopFinish() {
            return reader->getLoopFinish();
        }

    private:
        bool envelopeEnabled = false;
        std::atomic<EnvelopeStage> envelopeState{ENV_IDLE};
        std::atomic<float> gainTarget{1.0f};
        float envelopeGain = 0.0f, envelopeStep = 0.0f, currentGain = 1.0f;

        void changeEnvelope(EnvelopeStage stage, uint32_t frames, bool reset) {
            const bool intEnabled = NVIC_IS_ENABLED(IRQ_SOFTWARE) != 0;
            AudioNoInterrupts();
            if (reset) envelopeGain = 0.0f;
            if (stage == ENV_ATTACK && reset) currentGain = gainTarget.load();
            envelopeStep = frames ? 1.0f / frames : 1.0f;
            if (!frames) {
                envelopeGain = (stage == ENV_ATTACK || stage == ENV_RECOVER) ? 1.0f : 0.0f;
                stage = envelopeGain > 0.0f ? ENV_SUSTAIN : ENV_IDLE;
            }
            envelopeState.store(stage);
            if (intEnabled) AudioInterrupts();
        }

        void applyEnvelope(int16_t **data, int channels, unsigned int n) {
            const float target = gainTarget.load();
            const float gainStep = (target - currentGain) / AUDIO_BLOCK_SAMPLES;
            for (unsigned int i = 0; i < n; ++i) {
                const float gain = envelopeGain * currentGain;
                for (int ch = 0; ch < channels; ++ch) {
                    const float sample = data[ch][i] * gain;
                    data[ch][i] = int16_t(fmaxf(-32768.0f, fminf(32767.0f, sample)));
                }
                currentGain += gainStep;
                switch (envelopeState.load()) {
                    case ENV_ATTACK: case ENV_RECOVER:
                        envelopeGain = fminf(1.0f, envelopeGain + envelopeStep);
                        if (envelopeGain >= 1.0f) envelopeState.store(ENV_SUSTAIN);
                        break;
                    case ENV_RELEASE:
                        envelopeGain = fmaxf(0.0f, envelopeGain - envelopeStep);
                        if (envelopeGain <= 0.0f) envelopeState.store(ENV_IDLE);
                        break;
                    default: break;
                }
            }
        }

    protected:
        TResamplingReader *reader;
};

#endif // TEENSY_RESAMPLING_SDREADER_PLAYRESMP_H
