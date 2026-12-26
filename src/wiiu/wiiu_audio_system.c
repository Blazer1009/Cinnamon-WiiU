#include "wiiu_audio_system.h"

#include "../data_win.h"
#include "../utils.h"

#include <SDL2/SDL.h>

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "../../vendor/stb/vorbis/stb_vorbis.c"

static void WiiUAudio_bootLog(const char* message);
extern void WiiUDiag_audioStage(const char* stage);
extern void WiiUDiag_audioDecode(int32_t soundIndex, uint32_t offset, uint32_t size);
enum { WIIU_STREAM_DECODE_BUDGET = 16, WIIU_STREAM_MAX_FRAMES = 65536 };
static bool WiiUAudio_decodeSoundData(WiiUAudioSystem* wiiu, const uint8_t* data, size_t dataSize, WiiUDecodedSound* out);

__attribute__((weak)) void WiiUAudio_platformBootLog(const char* message) {
    (void) message;
}

static void WiiUAudio_bootLog(const char* message) {
    WiiUAudio_platformBootLog(message);
}

static uint16_t WiiUAudio_readLe16(const uint8_t* data) {
    return (uint16_t) ((uint16_t) data[0] | ((uint16_t) data[1] << 8));
}

static uint32_t WiiUAudio_readLe32(const uint8_t* data) {
    return
        ((uint32_t) data[0]) |
        ((uint32_t) data[1] << 8) |
        ((uint32_t) data[2] << 16) |
        ((uint32_t) data[3] << 24);
}

static float WiiUAudio_clampSample(float sample) {
    if (sample < -1.0f) return -1.0f;
    if (sample > 1.0f) return 1.0f;
    return sample;
}

static float WiiUAudio_clampStreamGain(float gain) {
    if (gain < 0.0f) return 0.0f;
    if (gain > 1.0f) return 1.0f;
    return gain;
}

static void WiiUAudio_resetInstance(WiiUSoundInstance* inst) {
    if (inst->audioStream != NULL) {
        SDL_FreeAudioStream(inst->audioStream);
    }
    if (inst->vorbisStream != NULL) {
        stb_vorbis_close(inst->vorbisStream);
    }
    free(inst->streamFileData);  // after the decoder that reads it
    free(inst->streamDecodeBuffer);
    free(inst->streamMixBuffer);
    memset(inst, 0, sizeof(*inst));
}

static bool WiiUAudio_shouldStreamSound(const Sound* sound) {
    if (sound == NULL || sound->file == NULL) return false;
    if ((sound->flags & 0x01) != 0) return false;
    return strncmp(sound->file, "mus_", 4) == 0;
}

static bool WiiUAudio_ensureStreamMixCapacity(WiiUSoundInstance* inst, uint32_t frameCapacity, uint32_t channelCount) {
    if (frameCapacity > WIIU_STREAM_MAX_FRAMES || channelCount == 0 || channelCount > 8) return false;
    if (inst->streamMixCapacity >= frameCapacity) return true;
    uint32_t newCapacity = inst->streamMixCapacity > 0 ? inst->streamMixCapacity : 1024;
    while (newCapacity < frameCapacity) newCapacity *= 2;
    float* newBuffer = realloc(inst->streamMixBuffer, (size_t) newCapacity * (size_t) channelCount * sizeof(float));
    if (newBuffer == NULL) {
        WiiUDiag_allocFailure("audio stream mix", (size_t) newCapacity * channelCount * sizeof(float));
        return false;
    }
    inst->streamMixBuffer = newBuffer;
    inst->streamMixCapacity = newCapacity;
    return true;
}

// Game thread only. The audio callback holds the device lock while it runs, so it
// must never wait for the SD card: the whole encoded file is loaded up front.
static uint8_t* WiiUAudio_readMusicFile(const char* path, uint32_t* outSize) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) return NULL;
    uint8_t* data = NULL;
    long size = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (size > 0 && size <= INT32_MAX && fseek(file, 0, SEEK_SET) == 0) {
        data = malloc((size_t) size);
        if (data == NULL) {
            WiiUDiag_allocFailure("music file", (size_t) size);
        } else if (fread(data, 1, (size_t) size, file) != (size_t) size) {
            free(data);
            data = NULL;
        }
    }
    fclose(file);
    if (data != NULL) *outSize = (uint32_t) size;
    return data;
}

static bool WiiUAudio_tryOpenVorbisStream(WiiUAudioSystem* wiiu, const char* path, WiiUSoundInstance* slot) {
    uint32_t fileSize = 0;
    uint8_t* fileData = WiiUAudio_readMusicFile(path, &fileSize);
    if (fileData == NULL) return false;

    int error = 0;
    stb_vorbis* vorbis = stb_vorbis_open_memory(fileData, (int) fileSize, &error, NULL);
    if (vorbis == NULL) {
        free(fileData);
        return false;
    }

    stb_vorbis_info info = stb_vorbis_get_info(vorbis);
    if (info.channels <= 0 || info.sample_rate <= 0) {
        stb_vorbis_close(vorbis);
        free(fileData);
        return false;
    }

    SDL_AudioStream* stream = SDL_NewAudioStream(
        AUDIO_F32SYS,
        (Uint8) info.channels,
        info.sample_rate,
        AUDIO_F32SYS,
        (Uint8) wiiu->audioSpec.channels,
        wiiu->audioSpec.freq
    );
    if (stream == NULL) {
        stb_vorbis_close(vorbis);
        free(fileData);
        return false;
    }

    uint32_t decodeFrames = 2048;
    float* decodeBuffer = safeMalloc((size_t) decodeFrames * (size_t) info.channels * sizeof(float));

    slot->streaming = true;
    slot->streamEof = false;
    slot->streamSourceChannels = info.channels;
    slot->streamSourceRate = info.sample_rate;
    slot->audioStream = stream;
    slot->vorbisStream = vorbis;
    slot->streamFileData = fileData;
    slot->streamFileSize = fileSize;
    slot->streamDecodeBuffer = decodeBuffer;
    slot->streamDecodeFrames = decodeFrames;
    return true;
}

static bool WiiUAudio_tryOpenMusicStream(WiiUAudioSystem* wiiu, const Sound* sound, WiiUSoundInstance* slot) {
    if (!WiiUAudio_shouldStreamSound(sound)) return false;

    const char* candidates[3] = { sound->file, NULL, NULL };
    char oggName[512];
    char wavName[512];
    if (strchr(sound->file, '.') == NULL) {
        snprintf(oggName, sizeof(oggName), "%s.ogg", sound->file);
        snprintf(wavName, sizeof(wavName), "%s.wav", sound->file);
        candidates[1] = oggName;
        candidates[2] = wavName;
    }

    repeat(3, i) {
        const char* candidate = candidates[i];
        if (candidate == NULL) continue;

        char* path = wiiu->fileSystem->vtable->resolvePath(wiiu->fileSystem, candidate);
        if (path != NULL) {
            bool ok = WiiUAudio_tryOpenVorbisStream(wiiu, path, slot);
            free(path);
            if (ok) return true;
        }

        char contentPath[640];
        snprintf(contentPath, sizeof(contentPath), "/vol/content/%s", candidate);
        if (WiiUAudio_tryOpenVorbisStream(wiiu, contentPath, slot)) return true;

        snprintf(contentPath, sizeof(contentPath), "./content/%s", candidate);
        if (WiiUAudio_tryOpenVorbisStream(wiiu, contentPath, slot)) return true;
    }

    return false;
}

// Called by the mixer. Never retry a failing/empty looping stream indefinitely.
// A per-callback budget also bounds work for short loops and slow conversions.
static void WiiUAudio_fillMusicStream(WiiUAudioSystem* wiiu, WiiUSoundInstance* inst,
        uint32_t neededBytes, unsigned* budget) {
    if (!inst->streaming || inst->streamEof || inst->audioStream == NULL || inst->vorbisStream == NULL) return;
    bool justRewound = false;
    while (*budget > 0) {
        int available = SDL_AudioStreamAvailable(inst->audioStream);
        if (available < 0) {
            ++wiiu->streamFaults;
            inst->streamEof = true;
            return;
        }
        if ((uint32_t) available >= neededBytes) return;
        --*budget;
        WiiUDiag_audioDecode(inst->soundIndex, stb_vorbis_get_file_offset(inst->vorbisStream), inst->streamFileSize);
        WiiUDiag_audioStage("stream decode");
        int decodedFrames = stb_vorbis_get_samples_float_interleaved(
            inst->vorbisStream,
            inst->streamSourceChannels,
            inst->streamDecodeBuffer,
            (int) (inst->streamDecodeFrames * (uint32_t) inst->streamSourceChannels)
        );
        if (decodedFrames <= 0) {
            if (inst->loop && !justRewound) {
                WiiUDiag_audioStage("stream rewind");
                if (stb_vorbis_seek_start(inst->vorbisStream)) {
                    justRewound = true;
                    continue;
                }
            }
            if (inst->loop) ++wiiu->streamFaults;
            inst->streamEof = true;
            if (SDL_AudioStreamFlush(inst->audioStream) < 0) ++wiiu->streamFaults;
            return;
        }
        justRewound = false;

        WiiUDiag_audioStage("stream convert");
        if (SDL_AudioStreamPut(inst->audioStream, inst->streamDecodeBuffer,
                decodedFrames * inst->streamSourceChannels * (int) sizeof(float)) < 0) {
            ++wiiu->streamFaults;
            inst->streamEof = true;
            return;
        }
    }
}

static uint8_t* WiiUAudio_readFileBinary(const char* path, size_t* outSize) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) return NULL;

    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (size <= 0) {
        fclose(file);
        return NULL;
    }

    uint8_t* data = safeMalloc((size_t) size);
    size_t bytesRead = fread(data, 1, (size_t) size, file);
    fclose(file);
    if (bytesRead != (size_t) size) {
        free(data);
        return NULL;
    }

    *outSize = (size_t) size;
    return data;
}

static bool WiiUAudio_tryDecodeFile(WiiUAudioSystem* wiiu, const char* path, WiiUDecodedSound* out) {
    char buffer[256];
    snprintf(buffer, sizeof(buffer), "wiiu_audio: try path=%s", path);
    WiiUAudio_bootLog(buffer);

    size_t encodedSize = 0;
    uint8_t* encodedData = WiiUAudio_readFileBinary(path, &encodedSize);
    if (encodedData == NULL) return false;

    bool ok = WiiUAudio_decodeSoundData(wiiu, encodedData, encodedSize, out);
    free(encodedData);
    if (ok) WiiUAudio_bootLog("wiiu_audio: external decode ok");
    return ok;
}

static bool WiiUAudio_convertPcmS16ToDevice(
    WiiUAudioSystem* wiiu,
    const int16_t* pcm,
    uint32_t frameCount,
    int32_t srcChannels,
    int32_t srcSampleRate,
    WiiUDecodedSound* out
) {
    SDL_AudioCVT cvt;
    if (SDL_BuildAudioCVT(
            &cvt,
            AUDIO_S16SYS,
            (Uint8) srcChannels,
            srcSampleRate,
            AUDIO_F32SYS,
            (Uint8) wiiu->audioSpec.channels,
            wiiu->audioSpec.freq) < 0) {
        return false;
    }

    int srcBytes = (int) ((size_t) frameCount * srcChannels * sizeof(int16_t));
    cvt.len = srcBytes;
    cvt.buf = safeMalloc((size_t) cvt.len * cvt.len_mult);
    memcpy(cvt.buf, pcm, (size_t) srcBytes);

    if (SDL_ConvertAudio(&cvt) < 0) {
        free(cvt.buf);
        return false;
    }

    out->samples = safeMalloc((size_t) cvt.len_cvt);
    memcpy(out->samples, cvt.buf, (size_t) cvt.len_cvt);
    free(cvt.buf);

    out->sampleCount = (uint32_t) ((size_t) cvt.len_cvt / sizeof(float));
    out->channels = wiiu->audioSpec.channels;
    out->sampleRate = wiiu->audioSpec.freq;
    out->loaded = true;
    return true;
}

static bool WiiUAudio_decodeVorbis(WiiUAudioSystem* wiiu, const uint8_t* encodedData, size_t encodedSize, WiiUDecodedSound* out) {
    int channels = 0;
    int sampleRate = 0;
    short* decoded = NULL;
    int frameCount = stb_vorbis_decode_memory(encodedData, (int) encodedSize, &channels, &sampleRate, &decoded);
    if (frameCount <= 0 || decoded == NULL || channels <= 0 || sampleRate <= 0) {
        free(decoded);
        return false;
    }

    bool ok = WiiUAudio_convertPcmS16ToDevice(wiiu, decoded, (uint32_t) frameCount, channels, sampleRate, out);
    free(decoded);
    return ok;
}

static bool WiiUAudio_decodeWav(WiiUAudioSystem* wiiu, const uint8_t* encodedData, size_t encodedSize, WiiUDecodedSound* out) {
    if (encodedSize < 44) return false;
    if (memcmp(encodedData, "RIFF", 4) != 0 || memcmp(encodedData + 8, "WAVE", 4) != 0) return false;

    uint16_t formatTag = 0;
    uint16_t channels = 0;
    uint32_t sampleRate = 0;
    uint16_t bitsPerSample = 0;
    const uint8_t* sampleData = NULL;
    uint32_t sampleDataSize = 0;

    size_t offset = 12;
    while (offset + 8 <= encodedSize) {
        const uint8_t* chunk = encodedData + offset;
        uint32_t chunkSize = WiiUAudio_readLe32(chunk + 4);
        size_t payloadOffset = offset + 8;
        size_t paddedSize = (size_t) chunkSize + ((chunkSize & 1U) ? 1U : 0U);
        if (payloadOffset + chunkSize > encodedSize) return false;

        if (memcmp(chunk, "fmt ", 4) == 0) {
            if (chunkSize < 16) return false;
            formatTag = WiiUAudio_readLe16(encodedData + payloadOffset + 0);
            channels = WiiUAudio_readLe16(encodedData + payloadOffset + 2);
            sampleRate = WiiUAudio_readLe32(encodedData + payloadOffset + 4);
            bitsPerSample = WiiUAudio_readLe16(encodedData + payloadOffset + 14);
        } else if (memcmp(chunk, "data", 4) == 0) {
            sampleData = encodedData + payloadOffset;
            sampleDataSize = chunkSize;
        }

        offset = payloadOffset + paddedSize;
    }

    if (formatTag != 1 || channels == 0 || sampleRate == 0 || sampleData == NULL || sampleDataSize == 0) {
        return false;
    }
    if (bitsPerSample != 8 && bitsPerSample != 16) {
        return false;
    }

    uint32_t frameCount = bitsPerSample == 8
        ? sampleDataSize / channels
        : sampleDataSize / ((uint32_t) channels * 2U);
    if (frameCount == 0) return false;

    int16_t* interleaved = safeMalloc((size_t) frameCount * channels * sizeof(int16_t));
    if (bitsPerSample == 8) {
        repeat(frameCount, i) {
            repeat(channels, ch) {
                uint8_t sample = sampleData[(size_t) i * channels + ch];
                interleaved[(size_t) i * channels + ch] = (int16_t) ((((int32_t) sample) - 128) << 8);
            }
        }
    } else {
        repeat(frameCount, i) {
            repeat(channels, ch) {
                const uint8_t* samplePtr = sampleData + (((size_t) i * channels + ch) * 2U);
                interleaved[(size_t) i * channels + ch] = (int16_t) WiiUAudio_readLe16(samplePtr);
            }
        }
    }

    bool ok = WiiUAudio_convertPcmS16ToDevice(wiiu, interleaved, frameCount, channels, sampleRate, out);
    if (ok) {
        // Beta 21: source format and length before and after conversion.
        char info[192];
        snprintf(info, sizeof(info), "wiiu_audio: wav %uch %uHz %ubit seconds=%.3f converted_seconds=%.3f",
            (unsigned) channels, (unsigned) sampleRate, (unsigned) bitsPerSample,
            (double) frameCount / sampleRate,
            (double) out->sampleCount / out->channels / out->sampleRate);
        WiiUAudio_bootLog(info);
    }
    free(interleaved);
    return ok;
}

static bool WiiUAudio_decodeSoundData(WiiUAudioSystem* wiiu, const uint8_t* data, size_t dataSize, WiiUDecodedSound* out) {
    memset(out, 0, sizeof(*out));
    if (WiiUAudio_decodeWav(wiiu, data, dataSize, out)) return true;
    if (WiiUAudio_decodeVorbis(wiiu, data, dataSize, out)) return true;
    return false;
}

extern void WiiUDiag_audioEnter(void);
extern void WiiUDiag_audioFinish(void);

static void WiiUAudio_callback(void* userdata, Uint8* stream, int len) {
    WiiUDiag_audioEnter();
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) userdata;
    if (stream == NULL || len <= 0) {
        WiiUDiag_audioFinish();
        return;
    }
    uint32_t sampleCount = (uint32_t) (len / (int) sizeof(float));
    float* out = (float*) stream;
    memset(stream, 0, (size_t) len);
    WiiUDiag_audioStage("mix");

    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUSoundInstance* inst = &wiiu->instances[i];
        if (!inst->active || inst->paused) continue;

        float gain = inst->currentGain * inst->sondVolume * wiiu->masterGain;
        double step = (double) inst->pitch * (double) inst->sondPitch;
        if (!isfinite(step) || step <= 0.0) step = 1.0;
        // Guard float-to-integer conversions and bounded stream allocation.
        if (step > 16.0) step = 16.0;
        if (!isfinite(inst->position) || inst->position < 0.0 || inst->position > (double) UINT32_MAX - 16.0)
            inst->position = 0.0;

        if (inst->streaming) {
            gain = WiiUAudio_clampStreamGain(gain);
            uint32_t channelCount = (uint32_t) (wiiu->audioSpec.channels > 0 ? wiiu->audioSpec.channels : 2);
            uint32_t outFrames = sampleCount / channelCount;
            double required = outFrames * step + 4.0;
            if (required > WIIU_STREAM_MAX_FRAMES ||
                inst->streamMixFrames > WIIU_STREAM_MAX_FRAMES - (uint32_t) required) {
                ++wiiu->streamFaults;
                WiiUAudio_resetInstance(inst);
                continue;
            }
            uint32_t neededFrames = (uint32_t) required;
            if (!WiiUAudio_ensureStreamMixCapacity(inst, inst->streamMixFrames + neededFrames, channelCount)) {
                ++wiiu->streamFaults;
                WiiUAudio_resetInstance(inst);
                continue;
            }

            unsigned budget = WIIU_STREAM_DECODE_BUDGET;
            uint32_t wantedFrames = neededFrames;
            while (inst->streamMixFrames < wantedFrames) {
                uint32_t missingFrames = wantedFrames - inst->streamMixFrames;
                uint32_t missingBytes = missingFrames * channelCount * (uint32_t) sizeof(float);
                WiiUDiag_audioStage("stream fill");
                WiiUAudio_fillMusicStream(wiiu, inst, missingBytes, &budget);
                WiiUDiag_audioStage("mix");
                int availBytes = SDL_AudioStreamAvailable(inst->audioStream);
                if (availBytes < 0) {
                    if (!inst->streamEof) ++wiiu->streamFaults;
                    WiiUAudio_resetInstance(inst);
                    break;
                }
                if (availBytes == 0) break;
                if ((uint32_t) availBytes % (channelCount * sizeof(float)) != 0) {
                    ++wiiu->streamFaults;
                    WiiUAudio_resetInstance(inst);
                    break;
                }
                uint32_t freeFrames = inst->streamMixCapacity - inst->streamMixFrames;
                uint32_t pullFrames = (uint32_t) availBytes / (channelCount * (uint32_t) sizeof(float));
                if (pullFrames > freeFrames) pullFrames = freeFrames;
                if (pullFrames == 0) break;
                int gotBytes = SDL_AudioStreamGet(
                    inst->audioStream,
                    inst->streamMixBuffer + ((size_t) inst->streamMixFrames * channelCount),
                    (int) (pullFrames * channelCount * (uint32_t) sizeof(float))
                );
                if (gotBytes < 0 || (uint32_t) gotBytes % (channelCount * sizeof(float)) != 0 ||
                    (uint32_t) gotBytes > pullFrames * channelCount * sizeof(float)) {
                    ++wiiu->streamFaults;
                    WiiUAudio_resetInstance(inst);
                    break;
                }
                if (gotBytes == 0) break;
                inst->streamMixFrames += (uint32_t) gotBytes / (channelCount * (uint32_t) sizeof(float));
            }

            if (!inst->active) continue;
            if (budget == 0 && inst->streamMixFrames < wantedFrames) ++wiiu->streamBudgetHits;
            WiiUDiag_audioStage("stream mix");
            uint32_t mixedFrames = 0;
            for (uint32_t outFrame = 0; outFrame < outFrames; outFrame++) {
                double position = inst->position;
                uint32_t frameIndex = (uint32_t) position;
                if (frameIndex >= inst->streamMixFrames) {
                    if (inst->streamEof && SDL_AudioStreamAvailable(inst->audioStream) == 0) {
                        WiiUAudio_resetInstance(inst);
                    }
                    break;
                }

                uint32_t nextFrameIndex = frameIndex + 1;
                if (nextFrameIndex >= inst->streamMixFrames) {
                    nextFrameIndex = frameIndex;
                }

                float frac = (float) (position - (double) frameIndex);
                uint32_t srcBase0 = frameIndex * channelCount;
                uint32_t srcBase1 = nextFrameIndex * channelCount;
                uint32_t outBase = outFrame * channelCount;
                repeat(channelCount, ch) {
                    float s0 = inst->streamMixBuffer[srcBase0 + ch];
                    float s1 = inst->streamMixBuffer[srcBase1 + ch];
                    float sample = s0 + (s1 - s0) * frac;
                    out[outBase + ch] += sample * gain;
                }
                inst->position = position + step;
                mixedFrames = outFrame + 1;
            }

            uint32_t consumedFrames = (uint32_t) inst->position;
            if (consumedFrames > inst->streamMixFrames) consumedFrames = inst->streamMixFrames;
            if (consumedFrames > 0) {
                uint32_t remainingFrames = inst->streamMixFrames - consumedFrames;
                if (remainingFrames > 0) {
                    memmove(
                        inst->streamMixBuffer,
                        inst->streamMixBuffer + ((size_t) consumedFrames * channelCount),
                        (size_t) remainingFrames * channelCount * sizeof(float)
                    );
                }
                inst->streamMixFrames = remainingFrames;
                inst->position -= (double) consumedFrames;
                if (inst->position < 0.0) inst->position = 0.0;
            }

            (void) mixedFrames;
            continue;
        }

        if (inst->decoded == NULL || inst->decoded->samples == NULL) continue;
        WiiUDecodedSound* decoded = inst->decoded;
        uint32_t channelCount = (uint32_t) (decoded->channels > 0 ? decoded->channels : 1);
        uint32_t frameCount = decoded->sampleCount / channelCount;
        if (frameCount == 0) {
            WiiUAudio_resetInstance(inst);
            continue;
        }

        for (uint32_t outPos = 0; outPos + channelCount <= sampleCount; outPos += channelCount) {
            double position = inst->position;
            uint32_t frameIndex = (uint32_t) position;
            if (frameIndex >= frameCount) {
                if (inst->loop) {
                    inst->position = 0.0;
                    position = 0.0;
                    frameIndex = 0;
                } else {
                    WiiUAudio_resetInstance(inst);
                    break;
                }
            }

            uint32_t nextFrameIndex = frameIndex + 1;
            if (nextFrameIndex >= frameCount) {
                nextFrameIndex = inst->loop ? 0 : frameIndex;
            }

            float frac = (float) (position - (double) frameIndex);
            uint32_t srcBase0 = frameIndex * channelCount;
            uint32_t srcBase1 = nextFrameIndex * channelCount;
            repeat(channelCount, ch) {
                float s0 = decoded->samples[srcBase0 + ch];
                float s1 = decoded->samples[srcBase1 + ch];
                float sample = s0 + (s1 - s0) * frac;
                out[outPos + ch] += sample * gain;
            }
            inst->position = position + step;
        }
    }

    WiiUDiag_audioStage("clip");
    repeat(sampleCount, i) {
        out[i] = WiiUAudio_clampSample(out[i]);
    }
    WiiUDiag_audioFinish();
}

static bool WiiUAudio_decodeSound(WiiUAudioSystem* wiiu, Sound* sound, WiiUDecodedSound* out) {
    bool isEmbedded = (sound->flags & 0x01) != 0;
    char buffer[256];
    snprintf(
        buffer,
        sizeof(buffer),
        "wiiu_audio: decodeSound begin embedded=%s flags=0x%08X group=%d audioFile=%d file=%s",
        isEmbedded ? "true" : "false",
        sound->flags,
        sound->audioGroup,
        sound->audioFile,
        sound->file != NULL ? sound->file : "<null>"
    );
    WiiUAudio_bootLog(buffer);

    if (sound->audioFile >= 0 && (uint32_t) sound->audioFile < wiiu->base.dataWin->audo.count) {
        AudioEntry* entry = &wiiu->base.dataWin->audo.entries[sound->audioFile];
        if (entry->data == NULL) {
            DataWin_loadAudio(wiiu->base.dataWin, (uint32_t) sound->audioFile);
        }
        snprintf(
            buffer,
            sizeof(buffer),
            "wiiu_audio: audo entry idx=%d off=%u size=%u loaded=%s",
            sound->audioFile,
            entry->dataOffset,
            entry->dataSize,
            entry->data != NULL ? "true" : "false"
        );
        WiiUAudio_bootLog(buffer);
        if (entry->data != NULL && entry->dataSize >= 4) {
            snprintf(
                buffer,
                sizeof(buffer),
                "wiiu_audio: audo head %02X %02X %02X %02X",
                entry->data[0],
                entry->data[1],
                entry->data[2],
                entry->data[3]
            );
            WiiUAudio_bootLog(buffer);
        }
    }

    if (isEmbedded) {
        if (sound->audioFile < 0 || (uint32_t) sound->audioFile >= wiiu->base.dataWin->audo.count) return false;
        AudioEntry* entry = &wiiu->base.dataWin->audo.entries[sound->audioFile];
        if (entry->data == NULL) return false;
        if (!WiiUAudio_decodeSoundData(wiiu, entry->data, entry->dataSize, out)) {
            WiiUAudio_bootLog("wiiu_audio: embedded decode failed");
            return false;
        }
        return true;
    }

    if (sound->file != NULL && sound->file[0] != '\0') {
        const char* candidates[3] = { sound->file, NULL, NULL };
        char oggName[512];
        char wavName[512];
        if (strchr(sound->file, '.') == NULL) {
            snprintf(oggName, sizeof(oggName), "%s.ogg", sound->file);
            snprintf(wavName, sizeof(wavName), "%s.wav", sound->file);
            candidates[1] = oggName;
            candidates[2] = wavName;
        }

        repeat(3, i) {
            const char* candidate = candidates[i];
            if (candidate == NULL) continue;
            char* path = wiiu->fileSystem->vtable->resolvePath(wiiu->fileSystem, candidate);
            if (path != NULL) {
                bool ok = WiiUAudio_tryDecodeFile(wiiu, path, out);
                free(path);
                if (ok) return true;
            }

            char contentPath[640];
            snprintf(contentPath, sizeof(contentPath), "/vol/content/%s", candidate);
            if (WiiUAudio_tryDecodeFile(wiiu, contentPath, out)) return true;

            snprintf(contentPath, sizeof(contentPath), "./content/%s", candidate);
            if (WiiUAudio_tryDecodeFile(wiiu, contentPath, out)) return true;
        }
    }

    if (sound->audioFile >= 0 && (uint32_t) sound->audioFile < wiiu->base.dataWin->audo.count) {
        AudioEntry* entry = &wiiu->base.dataWin->audo.entries[sound->audioFile];
        if (entry->data != NULL && entry->dataSize > 0) {
            WiiUAudio_bootLog("wiiu_audio: trying AUDO fallback");
            if (WiiUAudio_decodeSoundData(wiiu, entry->data, entry->dataSize, out)) {
                WiiUAudio_bootLog("wiiu_audio: AUDO fallback decode ok");
                return true;
            }
        }
    }

    WiiUAudio_bootLog("wiiu_audio: external decode failed");
    return false;
}

static WiiUSoundInstance* WiiUAudio_findInstanceById(WiiUAudioSystem* wiiu, int32_t instanceId) {
    if (instanceId < WIIU_SOUND_INSTANCE_ID_BASE) return NULL;
    int32_t slotIndex = (instanceId - WIIU_SOUND_INSTANCE_ID_BASE) % MAX_WIIU_SOUND_INSTANCES;
    WiiUSoundInstance* inst = &wiiu->instances[slotIndex];
    if (!inst->active || inst->instanceId != instanceId) return NULL;
    return inst;
}

static WiiUSoundInstance* WiiUAudio_findFreeSlot(WiiUAudioSystem* wiiu) {
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        if (!wiiu->instances[i].active) return &wiiu->instances[i];
    }

    WiiUSoundInstance* best = NULL;
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUSoundInstance* inst = &wiiu->instances[i];
        if (!inst->loop) {
            if (best == NULL || best->priority > inst->priority) best = inst;
        }
    }

    if (best != NULL) {
        WiiUAudio_resetInstance(best);
    }
    return best;
}

static void WiiUAudioSystem_init(AudioSystem* audio, DataWin* dataWin, FileSystem* fileSystem) {
    WiiUAudio_bootLog("wiiu_audio: init begin");
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    wiiu->base.dataWin = dataWin;
    wiiu->fileSystem = fileSystem;
    wiiu->masterGain = 1.0f;
    wiiu->decodedSounds = safeCalloc(dataWin->sond.count, sizeof(WiiUDecodedSound));
    wiiu->loadedGroups = safeCalloc(dataWin->agrp.count > 0 ? dataWin->agrp.count : 1, sizeof(bool));

    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            char buffer[256];
            snprintf(buffer, sizeof(buffer), "wiiu_audio: SDL_InitSubSystem failed: %s", SDL_GetError());
            WiiUAudio_bootLog(buffer);
            return;
        }
    }

    SDL_AudioSpec desired;
    SDL_zero(desired);
    desired.freq = 44100;
    desired.format = AUDIO_F32SYS;
    desired.channels = 2;
    desired.samples = 1024;
    desired.callback = WiiUAudio_callback;
    desired.userdata = wiiu;

    wiiu->deviceId = SDL_OpenAudioDevice(NULL, 0, &desired, &wiiu->audioSpec, 0);
    if (wiiu->deviceId == 0) {
        char buffer[256];
        snprintf(buffer, sizeof(buffer), "wiiu_audio: SDL_OpenAudioDevice failed: %s", SDL_GetError());
        WiiUAudio_bootLog(buffer);
        return;
    }

    SDL_PauseAudioDevice(wiiu->deviceId, 0);
    wiiu->initialized = true;
    WiiUAudio_bootLog("wiiu_audio: init end");
}

static void WiiUAudioSystem_destroy(AudioSystem* audio) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId != 0) {
        SDL_PauseAudioDevice(wiiu->deviceId, 1);
        SDL_LockAudioDevice(wiiu->deviceId);
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->audioStream != NULL) {
                SDL_FreeAudioStream(inst->audioStream);
                inst->audioStream = NULL;
            }
            if (inst->vorbisStream != NULL) {
                stb_vorbis_close(inst->vorbisStream);
                inst->vorbisStream = NULL;
            }
            inst->streaming = false;
            inst->active = false;
        }
        SDL_UnlockAudioDevice(wiiu->deviceId);

        SDL_CloseAudioDevice(wiiu->deviceId);
        wiiu->deviceId = 0;
    }
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUAudio_resetInstance(&wiiu->instances[i]);
    }
    if (wiiu->decodedSounds != NULL) {
        repeat(wiiu->base.dataWin->sond.count, i) {
            free(wiiu->decodedSounds[i].samples);
        }
        free(wiiu->decodedSounds);
    }
    free(wiiu->loadedGroups);
    free(wiiu->mixBuffer);
    free(wiiu->streamScratch);
    free(audio);
}

// Beta 20: name every live voice, so a sound that keeps playing can be identified.
// Logs when the set of voices changes (checked twice a second) and every ~10 s.
static void WiiUAudio_logVoices(WiiUAudioSystem* wiiu) {
    static uint32_t ticks, lastSignature;
    if (++ticks % 15 != 0) return;

    char line[768];
    int used = snprintf(line, sizeof(line), "wiiu_voices:");
    uint32_t signature = 2166136261u;
    DataWin* dw = wiiu->base.dataWin;

    SDL_LockAudioDevice(wiiu->deviceId);
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUSoundInstance* inst = &wiiu->instances[i];
        if (!inst->active) continue;
        signature = (signature ^ (uint32_t) inst->instanceId) * 16777619u;
        signature = (signature ^ (uint32_t) inst->paused) * 16777619u;
        if (used < 0 || (size_t) used >= sizeof(line)) continue;
        const char* name = (uint32_t) inst->soundIndex < dw->sond.count ? dw->sond.sounds[inst->soundIndex].name : NULL;
        used += snprintf(line + used, sizeof(line) - (size_t) used, " [%d]%s%s%s%s vol=%.2f pitch=%.2f",
            (int) i, name != NULL ? name : "?", inst->loop ? " loop" : "",
            inst->streaming ? " stream" : "", inst->paused ? " paused" : "",
            (double) (inst->currentGain * inst->sondVolume * wiiu->masterGain),
            (double) (inst->pitch * inst->sondPitch));
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);

    if (signature == lastSignature && ticks % 300 != 0) return;
    lastSignature = signature;
    WiiUAudio_bootLog(line);
}

static void WiiUAudioSystem_update(AudioSystem* audio, float deltaTime) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    WiiUAudio_logVoices(wiiu);

    SDL_LockAudioDevice(wiiu->deviceId);
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUSoundInstance* inst = &wiiu->instances[i];
        if (!inst->active) continue;

        if (inst->fadeTimeRemaining > 0.0f) {
            inst->fadeTimeRemaining -= deltaTime;
            if (inst->fadeTimeRemaining <= 0.0f) {
                inst->fadeTimeRemaining = 0.0f;
                inst->currentGain = inst->targetGain;
            } else {
                float t = 1.0f - (inst->fadeTimeRemaining / inst->fadeTotalTime);
                inst->currentGain = inst->startGain + (inst->targetGain - inst->startGain) * t;
            }
        }
    }
    // Sample retained audio memory periodically; no allocations or logging in the callback.
    if (++wiiu->debugUpdateCounter >= 300) {
        wiiu->debugUpdateCounter = 0;
        uint64_t decodedBytes = 0;
        uint64_t rawBytes = 0;
        uint64_t streamBytes = 0;
        uint32_t decodedCount = 0;
        uint32_t activeCount = 0;
        DataWin* dw = wiiu->base.dataWin;
        repeat(dw->sond.count, i) {
            if (wiiu->decodedSounds[i].samples != NULL) {
                decodedCount++;
                decodedBytes += (uint64_t) wiiu->decodedSounds[i].sampleCount * sizeof(float);
            }
        }
        repeat(dw->audo.count, i) {
            if (dw->audo.entries[i].data != NULL) rawBytes += dw->audo.entries[i].dataSize;
        }
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active) activeCount++;
            streamBytes += inst->streamFileSize;
            if (inst->streamDecodeBuffer != NULL) {
                streamBytes += (uint64_t) inst->streamDecodeFrames * inst->streamSourceChannels * sizeof(float);
            }
            if (inst->streamMixBuffer != NULL) {
                streamBytes += (uint64_t) inst->streamMixCapacity * wiiu->audioSpec.channels * sizeof(float);
            }
        }
        uint32_t streamFaults = wiiu->streamFaults;
        uint32_t streamBudgetHits = wiiu->streamBudgetHits;
        SDL_UnlockAudioDevice(wiiu->deviceId);

        char buffer[320];
        snprintf(buffer, sizeof(buffer),
            "wiiu_audio: mem decoded_count=%u decoded_bytes=%llu raw_bytes=%llu active=%u stream_buffer_bytes=%llu stream_faults=%u budget_hits=%u",
            (unsigned) decodedCount, (unsigned long long) decodedBytes,
            (unsigned long long) rawBytes, (unsigned) activeCount, (unsigned long long) streamBytes,
            (unsigned) streamFaults, (unsigned) streamBudgetHits);
        WiiUAudio_bootLog(buffer);
        return;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static int32_t WiiUAudioSystem_playSound(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    DataWin* dw = wiiu->base.dataWin;
    char buffer[192];
    snprintf(buffer, sizeof(buffer), "wiiu_audio: playSound begin sound=%d priority=%d loop=%s", soundIndex, priority, loop ? "true" : "false");
    WiiUAudio_bootLog(buffer);

    if (soundIndex < 0 || (uint32_t) soundIndex >= dw->sond.count) return -1;
    if (wiiu->deviceId == 0) {
        WiiUAudio_bootLog("wiiu_audio: SDL device unavailable");
        return -1;
    }

    // Game thread is the sole creator of decoded cache entries. Prepare all
    // resources locally while the SDL callback continues mixing other sounds.
    Sound* sound = &dw->sond.sounds[soundIndex];
    WiiUSoundInstance prepared = {0};
    prepared.loop = loop;
    prepared.soundIndex = soundIndex;
    prepared.priority = priority;
    prepared.currentGain = 1.0f;
    prepared.targetGain = 1.0f;
    prepared.startGain = 1.0f;
    prepared.pitch = 1.0f;
    prepared.sondVolume = sound->volume;
    prepared.sondPitch = sound->pitch <= 0.0f ? 1.0f : sound->pitch;

    WiiUDecodedSound decodedNew = {0};
    WiiUDecodedSound* decoded = &wiiu->decodedSounds[soundIndex];
    // Log only music starts and first-time loads, so text blips don't flood the SD card.
    bool traced = WiiUAudio_shouldStreamSound(sound) || !decoded->loaded;
    if (traced) {
        snprintf(buffer, sizeof(buffer), "wiiu_audio: beta16 load begin sound=%d loop=%d file=%.96s",
            soundIndex, (int) loop, sound->file != NULL ? sound->file : "<null>");
        WiiUAudio_bootLog(buffer);
    }
    if (!WiiUAudio_tryOpenMusicStream(wiiu, sound, &prepared)) {
        if (!decoded->loaded && !WiiUAudio_decodeSound(wiiu, sound, &decodedNew)) {
            WiiUAudio_resetInstance(&prepared);
            free(decodedNew.samples);
            WiiUAudio_bootLog("wiiu_audio: resolveDecodedSound failed");
            return -1;
        }
        prepared.decoded = decoded;
    } else {
        // Allocate the usual stream queue before making the stream audible.
        uint32_t frames = (uint32_t) wiiu->audioSpec.samples + 4;
        if (!WiiUAudio_ensureStreamMixCapacity(&prepared, frames, wiiu->audioSpec.channels)) {
            WiiUAudio_resetInstance(&prepared);
            return -1;
        }
    }

    if (traced) WiiUAudio_bootLog("wiiu_audio: beta16 load done, waiting for audio lock");
    SDL_LockAudioDevice(wiiu->deviceId);
    WiiUSoundInstance* slot = WiiUAudio_findFreeSlot(wiiu);
    if (slot == NULL) {
        SDL_UnlockAudioDevice(wiiu->deviceId);
        WiiUAudio_resetInstance(&prepared);
        free(decodedNew.samples);
        WiiUAudio_bootLog("wiiu_audio: no free slot");
        return -1;
    }

    if (decodedNew.loaded) *decoded = decodedNew;
    WiiUAudio_resetInstance(slot);
    prepared.active = true;
    // Never hand out the same handle twice in a row for a slot: a script holding
    // a finished sound's handle must not stop or query the sound that replaced it.
    wiiu->nextInstanceCounter = (wiiu->nextInstanceCounter + 1) % 1000000;
    prepared.instanceId = WIIU_SOUND_INSTANCE_ID_BASE +
        wiiu->nextInstanceCounter * MAX_WIIU_SOUND_INSTANCES + (int32_t) (slot - wiiu->instances);
    *slot = prepared; // ownership moves to the live slot while callback is locked
    int32_t instanceId = slot->instanceId;
    SDL_UnlockAudioDevice(wiiu->deviceId);
    if (traced) {
        snprintf(buffer, sizeof(buffer), "wiiu_audio: beta16 started sound=%d instance=%d", soundIndex, instanceId);
        WiiUAudio_bootLog(buffer);
    }

    snprintf(buffer, sizeof(buffer), "wiiu_audio: playSound end sound=%d instance=%d", soundIndex, instanceId);
    WiiUAudio_bootLog(buffer);
    return instanceId;
}

static void WiiUAudioSystem_stopSound(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;

    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) WiiUAudio_resetInstance(inst);
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) WiiUAudio_resetInstance(inst);
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_stopAll(AudioSystem* audio) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    repeat(MAX_WIIU_SOUND_INSTANCES, i) { WiiUAudio_resetInstance(&wiiu->instances[i]); }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static bool WiiUAudioSystem_isPlaying(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return false;
    bool playing = false;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        playing = inst != NULL && inst->active && !inst->paused;
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && !inst->paused && inst->soundIndex == soundOrInstance) {
                playing = true;
                break;
            }
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
    return playing;
}
static void WiiUAudioSystem_pauseSound(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) inst->paused = true;
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) inst->paused = true;
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_resumeSound(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) inst->paused = false;
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) inst->paused = false;
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_pauseAll(AudioSystem* audio) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        if (wiiu->instances[i].active) wiiu->instances[i].paused = true;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_resumeAll(AudioSystem* audio) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        if (wiiu->instances[i].active) wiiu->instances[i].paused = false;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_setSoundGain(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) {
            if (timeMs == 0) {
                inst->currentGain = gain;
                inst->targetGain = gain;
                inst->fadeTimeRemaining = 0.0f;
            } else {
                inst->startGain = inst->currentGain;
                inst->targetGain = gain;
                inst->fadeTotalTime = (float) timeMs / 1000.0f;
                inst->fadeTimeRemaining = inst->fadeTotalTime;
            }
        }
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (!inst->active || inst->soundIndex != soundOrInstance) continue;
            if (timeMs == 0) {
                inst->currentGain = gain;
                inst->targetGain = gain;
                inst->fadeTimeRemaining = 0.0f;
            } else {
                inst->startGain = inst->currentGain;
                inst->targetGain = gain;
                inst->fadeTotalTime = (float) timeMs / 1000.0f;
                inst->fadeTimeRemaining = inst->fadeTotalTime;
            }
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static float WiiUAudioSystem_getSoundGain(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    float result = 0.0f;
    if (wiiu->deviceId == 0) return result;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) result = inst->currentGain;
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                result = inst->currentGain;
                break;
            }
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
    return result;
}
static void WiiUAudioSystem_setSoundPitch(AudioSystem* audio, int32_t soundOrInstance, float pitch) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    if (pitch <= 0.0f) pitch = 1.0f;

    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) inst->pitch = pitch;
        SDL_UnlockAudioDevice(wiiu->deviceId);
        return;
    }
    repeat(MAX_WIIU_SOUND_INSTANCES, i) {
        WiiUSoundInstance* inst = &wiiu->instances[i];
        if (inst->active && inst->soundIndex == soundOrInstance) inst->pitch = pitch;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static float WiiUAudioSystem_getSoundPitch(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    float result = 1.0f;
    if (wiiu->deviceId == 0) return result;
    SDL_LockAudioDevice(wiiu->deviceId);
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        WiiUSoundInstance* inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
        if (inst != NULL) result = inst->pitch;
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            WiiUSoundInstance* inst = &wiiu->instances[i];
            if (inst->active && inst->soundIndex == soundOrInstance) {
                result = inst->pitch;
                break;
            }
        }
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
    return result;
}
static float WiiUAudioSystem_getTrackPosition(AudioSystem* audio, int32_t soundOrInstance) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return 0.0f;
    float result = 0.0f;
    SDL_LockAudioDevice(wiiu->deviceId);
    WiiUSoundInstance* inst = NULL;
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            if (wiiu->instances[i].active && wiiu->instances[i].soundIndex == soundOrInstance) {
                inst = &wiiu->instances[i];
                break;
            }
        }
    }
    if (inst != NULL && inst->decoded != NULL && inst->decoded->sampleRate > 0 && inst->decoded->channels > 0) {
        result = (float) inst->position / (float) inst->decoded->sampleRate;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
    return result;
}

static void WiiUAudioSystem_setTrackPosition(AudioSystem* audio, int32_t soundOrInstance, float positionSeconds) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId == 0) return;
    SDL_LockAudioDevice(wiiu->deviceId);
    WiiUSoundInstance* inst = NULL;
    if (soundOrInstance >= WIIU_SOUND_INSTANCE_ID_BASE) {
        inst = WiiUAudio_findInstanceById(wiiu, soundOrInstance);
    } else {
        repeat(MAX_WIIU_SOUND_INSTANCES, i) {
            if (wiiu->instances[i].active && wiiu->instances[i].soundIndex == soundOrInstance) {
                inst = &wiiu->instances[i];
                break;
            }
        }
    }
    if (inst != NULL && inst->decoded != NULL && inst->decoded->channels > 0) {
        uint32_t frame = (uint32_t) (positionSeconds * (float) inst->decoded->sampleRate);
        uint32_t frameCount = inst->decoded->sampleCount / (uint32_t) inst->decoded->channels;
        inst->position = (double) frame;
        if ((uint32_t) inst->position >= frameCount) inst->position = 0.0;
    }
    SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_setMasterGain(AudioSystem* audio, float gain) {
    WiiUAudioSystem* wiiu = (WiiUAudioSystem*) audio;
    if (wiiu->deviceId != 0) SDL_LockAudioDevice(wiiu->deviceId);
    wiiu->masterGain = gain;
    if (wiiu->deviceId != 0) SDL_UnlockAudioDevice(wiiu->deviceId);
}

static void WiiUAudioSystem_setChannelCount(AudioSystem* audio, int32_t count) {
    (void) audio;
    (void) count;
}

static void WiiUAudioSystem_groupLoad(AudioSystem* audio, int32_t groupIndex) {
    (void) audio;
    (void) groupIndex;
}

static bool WiiUAudioSystem_groupIsLoaded(AudioSystem* audio, int32_t groupIndex) {
    (void) audio;
    (void) groupIndex;
    return true;
}

static AudioSystemVtable WiiUAudioSystemVtable = {
    .init = WiiUAudioSystem_init,
    .destroy = WiiUAudioSystem_destroy,
    .update = WiiUAudioSystem_update,
    .playSound = WiiUAudioSystem_playSound,
    .stopSound = WiiUAudioSystem_stopSound,
    .stopAll = WiiUAudioSystem_stopAll,
    .isPlaying = WiiUAudioSystem_isPlaying,
    .pauseSound = WiiUAudioSystem_pauseSound,
    .resumeSound = WiiUAudioSystem_resumeSound,
    .pauseAll = WiiUAudioSystem_pauseAll,
    .resumeAll = WiiUAudioSystem_resumeAll,
    .setSoundGain = WiiUAudioSystem_setSoundGain,
    .getSoundGain = WiiUAudioSystem_getSoundGain,
    .setSoundPitch = WiiUAudioSystem_setSoundPitch,
    .getSoundPitch = WiiUAudioSystem_getSoundPitch,
    .getTrackPosition = WiiUAudioSystem_getTrackPosition,
    .setTrackPosition = WiiUAudioSystem_setTrackPosition,
    .setMasterGain = WiiUAudioSystem_setMasterGain,
    .setChannelCount = WiiUAudioSystem_setChannelCount,
    .groupLoad = WiiUAudioSystem_groupLoad,
    .groupIsLoaded = WiiUAudioSystem_groupIsLoaded,
};

WiiUAudioSystem* WiiUAudioSystem_create(void) {
    WiiUAudio_bootLog("wiiu_audio: create begin");
    WiiUAudioSystem* audio = safeCalloc(1, sizeof(WiiUAudioSystem));
    audio->base.vtable = &WiiUAudioSystemVtable;
    audio->masterGain = 1.0f;
    WiiUAudio_bootLog("wiiu_audio: create end");
    return audio;
}