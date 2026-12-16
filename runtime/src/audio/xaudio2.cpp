#include "scarborough/runtime.h"
#include "scarborough/dispatch.h"
#include "scarborough/memory.h"
#include "scarborough/com.h"
#include "scarborough/mods.h"

#include <SDL3/SDL.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

namespace scarborough {

namespace {

struct Xa2MasteringVoice {
    uint32_t channels = 2;
    uint32_t sample_rate = 48000;
    float    volume = 1.0f;
};

struct Xa2SourceVoice {
    SDL_AudioStream* stream = nullptr;
    uint32_t channels = 2;
    uint32_t sample_rate = 48000;
    uint32_t bits_per_sample = 16;
    uint16_t format_tag = 1; // 1=PCM, 3=IEEE_FLOAT
    uint32_t callback_va = 0;
    bool     started = false;
    float    volume = 1.0f;
    uint64_t samples_played = 0;
    std::mutex mtx;
    std::deque<std::pair<uint32_t, uint32_t>> pending_ctxs; // (remaining_bytes_threshold, pContext)
};

struct Xa2Engine {
    uint32_t refcount = 1;
};

uint32_t g_vt_xa2 = 0;
uint32_t g_vt_xa2_master = 0;
uint32_t g_vt_xa2_source = 0;

template <uint32_t ArgBytes, uint32_t RetVal = 0>
void xa2_ok(CpuCtx* ctx) { ret_stdcall(ctx, ArgBytes, RetVal); }

// ---------------- IXAudio2SourceVoice (XAudio2 2.7 vtable: 19 base IXAudio2Voice + 11 source methods = 30) ----------------
void sv_GetVoiceDetails(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (v && out) {
        wr32(ctx->mem, out + 0, 0);
        wr32(ctx->mem, out + 4, v->channels);
        wr32(ctx->mem, out + 8, v->sample_rate);
    }
    ret_stdcall(ctx, 8, 0);
}
void sv_SetVolume(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    if (v) {
        v->volume = argf32(ctx, 1);
        if (v->stream) SDL_SetAudioStreamGain(v->stream, v->volume);
    }
    ret_stdcall(ctx, 12, 0);
}
void sv_GetVolume(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (out) wrf32(ctx->mem, out, v ? v->volume : 1.0f);
    ret_stdcall(ctx, 8, 0);
}
void sv_DestroyVoice(CpuCtx* ctx) {
    uint32_t self = arg32(ctx, 0);
    auto* v = com_get<Xa2SourceVoice>(ctx, self);
    if (v) {
        if (v->stream) SDL_DestroyAudioStream(v->stream);
        delete v;
    }
    com_destroy_object(self);
    ret_stdcall(ctx, 4, 0);
}
void sv_Start(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    if (v) {
        v->started = true;
        if (v->stream) SDL_ResumeAudioStreamDevice(v->stream);
    }
    ret_stdcall(ctx, 12, 0);
}
void sv_Stop(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    if (v) {
        v->started = false;
        if (v->stream) SDL_PauseAudioStreamDevice(v->stream);
    }
    ret_stdcall(ctx, 12, 0);
}
void sv_SubmitSourceBuffer(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    uint32_t buf_va = arg32(ctx, 1);
    if (v && buf_va) {
        // XAUDIO2_BUFFER: Flags(0), AudioBytes(4), pAudioData(8), PlayBegin(12), PlayLength(16), LoopBegin(20), LoopLength(24), LoopCount(28), pContext(32)
        uint32_t nbytes = rd32(ctx->mem, buf_va + 4);
        uint32_t data_va = rd32(ctx->mem, buf_va + 8);
        uint32_t pctx = rd32(ctx->mem, buf_va + 32);
        if (v->stream && data_va && nbytes > 0) {
            SDL_PutAudioStreamData(v->stream, ctx->mem + data_va, static_cast<int>(nbytes));
            uint32_t bpf = std::max(1u, v->channels * (v->bits_per_sample / 8));
            v->samples_played += nbytes / bpf;
        }
        // Fire OnBufferEnd callback synchronously if buffer was small/consumed (or track via GetState)
        if (v->callback_va) {
            uint32_t cb_vt = rd32(ctx->mem, v->callback_va);
            if (cb_vt) {
                // IXAudio2VoiceCallback::OnBufferEnd is vtable slot 4 (thiscall: ECX=callback, arg0=pContext)
                uint32_t on_buf_end = rd32(ctx->mem, cb_vt + 16);
                if (on_buf_end) {
                    // Notice: fire when SDL queue drains below threshold; for now queue and drain in GetState
                    std::lock_guard<std::mutex> lk(v->mtx);
                    v->pending_ctxs.push_back({ nbytes, pctx });
                }
            }
        }
    }
    ret_stdcall(ctx, 12, 0);
}
void sv_FlushSourceBuffers(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    if (v) {
        if (v->stream) SDL_ClearAudioStream(v->stream);
        std::lock_guard<std::mutex> lk(v->mtx);
        v->pending_ctxs.clear();
    }
    ret_stdcall(ctx, 4, 0);
}
void sv_GetState(CpuCtx* ctx) {
    auto* v = com_get<Xa2SourceVoice>(ctx, arg32(ctx, 0));
    uint32_t st_va = arg32(ctx, 1);
    uint32_t queued = 0;
    uint32_t cur_ctx = 0;
    std::deque<uint32_t> finished_ctxs;
    if (v) {
        int avail = v->stream ? SDL_GetAudioStreamQueued(v->stream) : 0;
        std::lock_guard<std::mutex> lk(v->mtx);
        while (!v->pending_ctxs.empty() && avail <= 8192) {
            finished_ctxs.push_back(v->pending_ctxs.front().second);
            v->pending_ctxs.pop_front();
        }
        queued = static_cast<uint32_t>(v->pending_ctxs.size());
        if (!v->pending_ctxs.empty()) cur_ctx = v->pending_ctxs.front().second;
    }
    if (v && v->callback_va && !finished_ctxs.empty()) {
        uint32_t cb_vt = rd32(ctx->mem, v->callback_va);
        uint32_t on_buf_end = cb_vt ? rd32(ctx->mem, cb_vt + 16) : 0;
        if (on_buf_end) {
            for (uint32_t pc : finished_ctxs) {
                guest_call_thiscall(ctx, on_buf_end, v->callback_va, &pc, 1);
            }
        }
    }
    if (st_va) {
        wr32(ctx->mem, st_va + 0, cur_ctx);
        wr32(ctx->mem, st_va + 4, queued);
        wr64(ctx->mem, st_va + 8, v ? v->samples_played : 0);
    }
    ret_stdcall(ctx, 8, 0);
}

// ---------------- IXAudio2 ----------------
void xa2_GetDeviceCount(CpuCtx* ctx) {
    if (uint32_t p = arg32(ctx, 1)) wr32(ctx->mem, p, 1);
    ret_stdcall(ctx, 8, 0);
}
void xa2_GetDeviceDetails(CpuCtx* ctx) {
    uint32_t idx = arg32(ctx, 1);
    uint32_t det_va = arg32(ctx, 2);
    if (idx != 0 || !det_va) { ret_stdcall(ctx, 12, 0x80070057u); return; }
    // XAUDIO2_DEVICE_DETAILS (size ~1068 bytes)
    std::memset(ctx->mem + det_va, 0, 1068);
    // DeviceID wchar[256] at 0, DisplayName wchar[256] at 512, Role at 1024, OutputFormat (WAVEFORMATEXTENSIBLE) at 1028
    const char* name = "Scarborough Linux Audio";
    for (size_t i = 0; name[i]; ++i) {
        wr16(ctx->mem, det_va + static_cast<uint32_t>(i * 2), static_cast<uint16_t>(name[i]));
        wr16(ctx->mem, det_va + 512 + static_cast<uint32_t>(i * 2), static_cast<uint16_t>(name[i]));
    }
    wr32(ctx->mem, det_va + 1024, 0xF); // GlobalDefaultDevice
    uint32_t wf = det_va + 1028;
    wr16(ctx->mem, wf + 0, 0xFFFE); // WAVE_FORMAT_EXTENSIBLE
    wr16(ctx->mem, wf + 2, 2);      // nChannels
    wr32(ctx->mem, wf + 4, 48000);  // nSamplesPerSec
    wr32(ctx->mem, wf + 8, 48000 * 8);
    wr16(ctx->mem, wf + 12, 8);     // nBlockAlign
    wr16(ctx->mem, wf + 14, 32);    // wBitsPerSample
    wr16(ctx->mem, wf + 16, 22);    // cbSize
    wr16(ctx->mem, wf + 18, 32);    // wValidBitsPerSample
    wr32(ctx->mem, wf + 20, 3);     // dwChannelMask = FL | FR
    ret_stdcall(ctx, 12, 0);
}
void xa2_Initialize(CpuCtx* ctx) { ret_stdcall(ctx, 12, 0); }
void xa2_CreateMasteringVoice(CpuCtx* ctx) {
    uint32_t out_va = arg32(ctx, 1);
    uint32_t ch = arg32(ctx, 2);
    uint32_t sr = arg32(ctx, 3);
    auto* mv = new Xa2MasteringVoice();
    mv->channels = ch ? ch : 2;
    mv->sample_rate = sr ? sr : 48000;
    uint32_t obj = com_create_object(g_vt_xa2_master, mv);
    if (out_va) wr32(ctx->mem, out_va, obj);
    std::fprintf(stderr, "[scarborough] XAudio2::CreateMasteringVoice(%u ch, %u Hz) -> 0x%08x\n", mv->channels, mv->sample_rate, obj);
    ret_stdcall(ctx, 28, 0);
}
void xa2_CreateSourceVoice(CpuCtx* ctx) {
    uint32_t out_va = arg32(ctx, 1);
    uint32_t wf_va  = arg32(ctx, 2);
    uint32_t cb_va  = arg32(ctx, 5);
    auto* sv = new Xa2SourceVoice();
    sv->callback_va = cb_va;
    if (wf_va) {
        sv->format_tag      = rd16(ctx->mem, wf_va + 0);
        sv->channels        = rd16(ctx->mem, wf_va + 2);
        sv->sample_rate     = rd32(ctx->mem, wf_va + 4);
        sv->bits_per_sample = rd16(ctx->mem, wf_va + 14);
        if (sv->format_tag == 0xFFFE) {
            uint16_t sub = rd16(ctx->mem, wf_va + 24);
            sv->format_tag = sub;
        }
    }
    if (!get_config().headless) {
        SDL_AudioSpec spec{};
        spec.channels = static_cast<int>(sv->channels ? sv->channels : 2);
        spec.freq = static_cast<int>(sv->sample_rate ? sv->sample_rate : 48000);
        if (sv->format_tag == 3 && sv->bits_per_sample == 32) spec.format = SDL_AUDIO_F32;
        else if (sv->bits_per_sample == 8) spec.format = SDL_AUDIO_U8;
        else spec.format = SDL_AUDIO_S16;
        sv->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
    }
    uint32_t obj = com_create_object(g_vt_xa2_source, sv);
    if (out_va) wr32(ctx->mem, out_va, obj);
    ret_stdcall(ctx, 32, 0);
}

void init_xa2_vtables() {
    if (g_vt_xa2) return;

    // IXAudio2MasteringVoice (19 base voice methods)
    std::vector<ComMethodDef> mv(20, { "Stub", &xa2_ok<4, 0> });
    mv[0]  = { "GetVoiceDetails", [](CpuCtx* c) {
        auto* m = com_get<Xa2MasteringVoice>(c, arg32(c, 0));
        uint32_t out = arg32(c, 1);
        if (out) { wr32(c->mem, out, 0); wr32(c->mem, out + 4, m ? m->channels : 2); wr32(c->mem, out + 8, m ? m->sample_rate : 48000); }
        ret_stdcall(c, 8, 0);
    }};
    mv[1]  = { "SetOutputVoices", &xa2_ok<8, 0> };
    mv[2]  = { "SetEffectChain",  &xa2_ok<8, 0> };
    mv[3]  = { "EnableEffect",    &xa2_ok<12, 0> };
    mv[4]  = { "DisableEffect",   &xa2_ok<12, 0> };
    mv[5]  = { "GetEffectState",  &xa2_ok<12, 0> };
    mv[6]  = { "SetEffectParameters", &xa2_ok<20, 0> };
    mv[7]  = { "GetEffectParameters", &xa2_ok<16, 0> };
    mv[8]  = { "SetFilterParameters", &xa2_ok<12, 0> };
    mv[9]  = { "GetFilterParameters", &xa2_ok<8, 0> };
    mv[10] = { "SetOutputFilterParameters", &xa2_ok<16, 0> };
    mv[11] = { "GetOutputFilterParameters", &xa2_ok<12, 0> };
    mv[12] = { "SetVolume", &xa2_ok<12, 0> };
    mv[13] = { "GetVolume", &xa2_ok<8, 0> };
    mv[14] = { "SetChannelVolumes", &xa2_ok<16, 0> };
    mv[15] = { "GetChannelVolumes", &xa2_ok<12, 0> };
    mv[16] = { "SetOutputMatrix", &xa2_ok<24, 0> };
    mv[17] = { "GetOutputMatrix", &xa2_ok<20, 0> };
    mv[18] = { "DestroyVoice", &xa2_ok<4, 0> };
    g_vt_xa2_master = com_create_vtable("IXAudio2MasteringVoice", mv);

    // IXAudio2SourceVoice (19 base + 11 source)
    std::vector<ComMethodDef> sv = mv;
    sv.resize(30, { "Stub", &xa2_ok<4, 0> });
    sv[0]  = { "GetVoiceDetails", &sv_GetVoiceDetails };
    sv[12] = { "SetVolume", &sv_SetVolume };
    sv[13] = { "GetVolume", &sv_GetVolume };
    sv[18] = { "DestroyVoice", &sv_DestroyVoice };
    sv[19] = { "Start", &sv_Start };
    sv[20] = { "Stop",  &sv_Stop };
    sv[21] = { "SubmitSourceBuffer", &sv_SubmitSourceBuffer };
    sv[22] = { "FlushSourceBuffers", &sv_FlushSourceBuffers };
    sv[23] = { "Discontinuity", &xa2_ok<4, 0> };
    sv[24] = { "ExitLoop", &xa2_ok<8, 0> };
    sv[25] = { "GetState", &sv_GetState };
    sv[26] = { "SetFrequencyRatio", &xa2_ok<12, 0> };
    sv[27] = { "GetFrequencyRatio", &xa2_ok<8, 0> };
    sv[28] = { "SetSourceSampleRate", &xa2_ok<8, 0> };
    g_vt_xa2_source = com_create_vtable("IXAudio2SourceVoice", sv);

    // IXAudio2 (2.7: 16 COM methods)
    g_vt_xa2 = com_create_vtable("IXAudio2", {
        { "QueryInterface",       &xa2_ok<12, 0x80004002u> },
        { "AddRef",               &xa2_ok<4, 2> },
        { "Release",              &xa2_ok<4, 1> },
        { "GetDeviceCount",       &xa2_GetDeviceCount },
        { "GetDeviceDetails",     &xa2_GetDeviceDetails },
        { "Initialize",           &xa2_Initialize },
        { "RegisterForCallbacks", &xa2_ok<8, 0> },
        { "UnregisterForCallbacks", &xa2_ok<8, 0> },
        { "CreateSourceVoice",    &xa2_CreateSourceVoice },
        { "CreateSubmixVoice",    &xa2_ok<32, 0> },
        { "CreateMasteringVoice", &xa2_CreateMasteringVoice },
        { "StartEngine",          &xa2_ok<4, 0> },
        { "StopEngine",           &xa2_ok<4, 0> },
        { "CommitChanges",        &xa2_ok<8, 0> },
        { "GetPerformanceData",   &xa2_ok<8, 0> },
        { "SetDebugConfiguration",&xa2_ok<12, 0> },
    });
}

// ---------------- Native WASAPI (IMMDeviceEnumerator -> IMMDevice -> IAudioClient -> IAudioRenderClient) ----------------

struct WasapiAudioClient {
    SDL_AudioStream* stream = nullptr;
    uint32_t sample_rate = 48000;
    uint32_t channels = 2;
    uint32_t bits_per_sample = 32;
    uint32_t block_align = 8;
    uint32_t buffer_frames = 2048;
    uint32_t staging_va = 0;
    uint32_t staging_bytes = 0;
    bool     started = false;
    bool     held = false; // device paused by Freeze Frame (F9)
    uint64_t frames_submitted = 0;
};

uint32_t g_vt_mmenum = 0;
uint32_t g_vt_mmdev  = 0;
uint32_t g_vt_acli   = 0;
uint32_t g_vt_arcli  = 0;

void wasapi_init_vtables();

void acli_Initialize(CpuCtx* ctx) {
    // (this, ShareMode, StreamFlags, hnsBufferDuration_lo, hnsBufferDuration_hi, hnsPeriodicity_lo, hnsPeriodicity_hi, pFormat, AudioSessionGuid) = 36 bytes
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t fmt_va = arg32(ctx, 7);
    if (c && fmt_va) {
        uint16_t tag = rd16(ctx->mem, fmt_va + 0);
        uint16_t ch  = rd16(ctx->mem, fmt_va + 2);
        uint32_t sr  = rd32(ctx->mem, fmt_va + 4);
        uint16_t ba  = rd16(ctx->mem, fmt_va + 12);
        uint16_t bps = rd16(ctx->mem, fmt_va + 14);
        bool is_float = (tag == 3);
        if (tag == 0xFFFEu) {
            uint32_t sub_d1 = rd32(ctx->mem, fmt_va + 24);
            is_float = (sub_d1 == 3);
        }
        c->channels = ch ? ch : 2;
        c->sample_rate = sr ? sr : 48000;
        c->bits_per_sample = bps ? bps : 32;
        c->block_align = ba ? ba : (c->channels * (c->bits_per_sample / 8));
        c->buffer_frames = 2048;
        c->staging_bytes = c->buffer_frames * c->block_align;
        c->staging_va = get_memory().heap_alloc(std::max(c->staging_bytes, 4096u), 16, true);

        if (!get_config().headless) {
            SDL_AudioSpec spec{};
            spec.freq = static_cast<int>(c->sample_rate);
            spec.channels = static_cast<int>(c->channels);
            spec.format = is_float ? SDL_AUDIO_F32 : (c->bits_per_sample == 16 ? SDL_AUDIO_S16 : SDL_AUDIO_S32);
            c->stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
            if (!c->stream) {
                std::fprintf(stderr, "[scarborough audio] SDL_OpenAudioDeviceStream failed: %s\n", SDL_GetError());
            } else {
                std::fprintf(stderr, "[scarborough audio] Native WASAPI -> SDL3 stream ready (%uHz, %uch, %ubit %s)\n",
                             c->sample_rate, c->channels, c->bits_per_sample, is_float ? "float" : "pcm");
            }
        }
    }
    ret_stdcall(ctx, 36, 0);
}

void acli_GetBufferSize(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    if (out) wr32(ctx->mem, out, c ? c->buffer_frames : 2048u);
    ret_stdcall(ctx, 8, 0);
}

void acli_GetStreamLatency(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 1);
    if (out) wr64(ctx->mem, out, 100000ull); // 10ms
    ret_stdcall(ctx, 8, 0);
}

void acli_GetCurrentPadding(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 1);
    uint32_t pad = 0;
    // Freeze Frame: the game polls this, so pause the device here while the frame is held. The queue then stays
    // full, the game's mixer stops writing, and all audio (cutscene voices included) resumes where it stopped.
    if (c && c->stream && c->started && mods_is_frame_held() != c->held) {
        c->held = !c->held;
        if (c->held) SDL_PauseAudioStreamDevice(c->stream); else SDL_ResumeAudioStreamDevice(c->stream);
    }
    if (c && c->stream && c->block_align > 0) {
        int q = SDL_GetAudioStreamQueued(c->stream);
        if (q > 0) pad = std::min(c->buffer_frames, static_cast<uint32_t>(q) / c->block_align);
    }
    if (out) wr32(ctx->mem, out, pad);
    ret_stdcall(ctx, 8, 0);
}

void acli_IsFormatSupported(CpuCtx* ctx) {
    if (uint32_t closest = arg32(ctx, 3)) wr32(ctx->mem, closest, 0);
    ret_stdcall(ctx, 16, 0); // S_OK
}

void acli_GetMixFormat(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 1);
    if (out) {
        // Allocate WAVEFORMATEXTENSIBLE (40 bytes) in guest heap (freed via CoTaskMemFree)
        uint32_t wf = get_memory().heap_alloc(40, 16, true);
        wr16(ctx->mem, wf + 0,  0xFFFEu);   // WAVE_FORMAT_EXTENSIBLE
        wr16(ctx->mem, wf + 2,  2);         // nChannels = 2 (stereo)
        wr32(ctx->mem, wf + 4,  48000);     // nSamplesPerSec = 48000
        wr32(ctx->mem, wf + 8,  48000 * 8); // nAvgBytesPerSec
        wr16(ctx->mem, wf + 12, 8);         // nBlockAlign (2 * 4)
        wr16(ctx->mem, wf + 14, 32);        // wBitsPerSample = 32
        wr16(ctx->mem, wf + 16, 22);        // cbSize
        wr16(ctx->mem, wf + 18, 32);        // wValidBitsPerSample
        wr32(ctx->mem, wf + 20, 3);         // dwChannelMask (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT)
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: {00000003-0000-0010-8000-00aa00389b71}
        wr32(ctx->mem, wf + 24, 0x00000003u);
        wr16(ctx->mem, wf + 28, 0x0000u);
        wr16(ctx->mem, wf + 30, 0x0010u);
        const uint8_t sub_tail[8] = { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 };
        std::memcpy(ctx->mem + wf + 32, sub_tail, 8);
        wr32(ctx->mem, out, wf);
    }
    ret_stdcall(ctx, 8, 0);
}

void acli_GetDevicePeriod(CpuCtx* ctx) {
    if (uint32_t d = arg32(ctx, 1)) wr64(ctx->mem, d, 100000ull);
    if (uint32_t m = arg32(ctx, 2)) wr64(ctx->mem, m, 30000ull);
    ret_stdcall(ctx, 12, 0);
}

void acli_Start(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    if (c) {
        c->started = true;
        c->held = false;
        if (c->stream) SDL_ResumeAudioStreamDevice(c->stream);
    }
    ret_stdcall(ctx, 4, 0);
}
void acli_Stop(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    if (c) {
        c->started = false;
        if (c->stream) SDL_PauseAudioStreamDevice(c->stream);
    }
    ret_stdcall(ctx, 4, 0);
}
void acli_Reset(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    if (c && c->stream) SDL_ClearAudioStream(c->stream);
    ret_stdcall(ctx, 4, 0);
}
void acli_GetService(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t out = arg32(ctx, 2);
    if (out) wr32(ctx->mem, out, com_create_object(g_vt_arcli, c));
    ret_stdcall(ctx, 12, 0);
}

void arcli_GetBuffer(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t req_frames = arg32(ctx, 1);
    uint32_t pp_data = arg32(ctx, 2);
    if (c && pp_data) {
        uint32_t need = req_frames * c->block_align;
        if (need > c->staging_bytes) {
            c->staging_bytes = need;
            c->staging_va = get_memory().heap_alloc(need, 16, true);
        }
        wr32(ctx->mem, pp_data, c->staging_va);
    }
    ret_stdcall(ctx, 12, 0);
}
void arcli_ReleaseBuffer(CpuCtx* ctx) {
    auto* c = com_get<WasapiAudioClient>(ctx, arg32(ctx, 0));
    uint32_t nframes = arg32(ctx, 1);
    uint32_t flags = arg32(ctx, 2);
    if (c && nframes > 0 && c->stream) {
        uint32_t nbytes = nframes * c->block_align;
        if (flags & 2u) {
            std::memset(ctx->mem + c->staging_va, 0, nbytes);
        }
        SDL_PutAudioStreamData(c->stream, ctx->mem + c->staging_va, static_cast<int>(nbytes));
        uint64_t prev = c->frames_submitted;
        c->frames_submitted += nframes;
        if (prev < 48000 && c->frames_submitted >= 48000) {
            std::fprintf(stderr, "[scarborough audio] Streaming live PCM audio (%llu frames submitted)\n",
                         static_cast<unsigned long long>(c->frames_submitted));
        }
    }
    ret_stdcall(ctx, 12, 0);
}

void mmdev_Activate(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 4);
    if (out) wr32(ctx->mem, out, com_create_object(g_vt_acli, new WasapiAudioClient()));
    ret_stdcall(ctx, 20, 0);
}

void mmenum_GetDefaultAudioEndpoint(CpuCtx* ctx) {
    uint32_t out = arg32(ctx, 3);
    if (out) wr32(ctx->mem, out, com_create_object(g_vt_mmdev, nullptr));
    ret_stdcall(ctx, 16, 0);
}

void wasapi_init_vtables() {
    if (g_vt_mmenum) return;
    g_vt_arcli = com_create_vtable("IAudioRenderClient", {
        { "QueryInterface", &xa2_ok<12, 0x80004002u> },
        { "AddRef",         &xa2_ok<4, 2> },
        { "Release",        &xa2_ok<4, 1> },
        { "GetBuffer",      &arcli_GetBuffer },
        { "ReleaseBuffer",  &arcli_ReleaseBuffer },
    });
    g_vt_acli = com_create_vtable("IAudioClient", {
        { "QueryInterface",    &xa2_ok<12, 0x80004002u> },
        { "AddRef",            &xa2_ok<4, 2> },
        { "Release",           &xa2_ok<4, 1> },
        { "Initialize",        &acli_Initialize },
        { "GetBufferSize",     &acli_GetBufferSize },
        { "GetStreamLatency",  &acli_GetStreamLatency },
        { "GetCurrentPadding", &acli_GetCurrentPadding },
        { "IsFormatSupported", &acli_IsFormatSupported },
        { "GetMixFormat",      &acli_GetMixFormat },
        { "GetDevicePeriod",   &acli_GetDevicePeriod },
        { "Start",             &acli_Start },
        { "Stop",              &acli_Stop },
        { "Reset",             &acli_Reset },
        { "SetEventHandle",    &xa2_ok<8, 0> },
        { "GetService",        &acli_GetService },
    });
    g_vt_mmdev = com_create_vtable("IMMDevice", {
        { "QueryInterface",    &xa2_ok<12, 0x80004002u> },
        { "AddRef",            &xa2_ok<4, 2> },
        { "Release",           &xa2_ok<4, 1> },
        { "Activate",          &mmdev_Activate },
        { "OpenPropertyStore", &xa2_ok<12, 0x80004001u> },
        { "GetId",             &xa2_ok<8, 0> },
        { "GetState",          [](CpuCtx* c) { if (uint32_t p = arg32(c, 1)) wr32(c->mem, p, 1); ret_stdcall(c, 8, 0); } },
    });
    g_vt_mmenum = com_create_vtable("IMMDeviceEnumerator", {
        { "QueryInterface",                       &xa2_ok<12, 0x80004002u> },
        { "AddRef",                               &xa2_ok<4, 2> },
        { "Release",                              &xa2_ok<4, 1> },
        { "EnumAudioEndpoints",                   &xa2_ok<16, 0x80004001u> },
        { "GetDefaultAudioEndpoint",              &mmenum_GetDefaultAudioEndpoint },
        { "GetDevice",                            &xa2_ok<12, 0x80004001u> },
        { "RegisterEndpointNotificationCallback", &xa2_ok<8, 0> },
        { "UnregisterEndpointNotificationCallback",&xa2_ok<8, 0> },
    });
}

} // namespace

uint32_t create_xaudio2_object() {
    init_xa2_vtables();
    return com_create_object(g_vt_xa2, new Xa2Engine());
}

uint32_t create_mmdevice_enumerator_object() {
    wasapi_init_vtables();
    return com_create_object(g_vt_mmenum, nullptr);
}

void register_xaudio2_shims() {
    register_dll_export("xaudio2_7.dll", "XAudio2Create", [](CpuCtx* ctx) {
        uint32_t out_va = arg32(ctx, 0);
        if (out_va) wr32(ctx->mem, out_va, create_xaudio2_object());
        ret_stdcall(ctx, 12, 0);
    });
}

} // namespace scarborough
