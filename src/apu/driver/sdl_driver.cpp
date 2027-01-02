#include <apu/audio.h>
#include <apu/xma_hw.h>
#include <cpu/guest_thread.h>
#include <kernel/heap.h>
#include <os/logger.h>
#include <ui/game_window.h>
#include <user/config.h>
#include <reports/crash_report.h>

static PPCFunc* g_clientCallback{};
static uint32_t g_clientCallbackParam{}; // pointer in guest memory
static SDL_AudioStream* g_audioStream{};
static bool g_downMixToStereo;

static void CreateAudioDevice()
{
    if (g_audioStream != nullptr)
    {
        SDL_DestroyAudioStream(g_audioStream); // also closes the device it opened
        g_audioStream = nullptr;
    }

    bool surround = Config::ChannelConfiguration == EChannelConfiguration::Surround;

    // SDL3 converts the stream to whatever the device runs at, so a surround stream on a stereo
    // device would be down-mixed by SDL. We down-mix ourselves (see XAudioSubmitFrame), so ask the
    // device what it has and only use 6 channels when it really provides them.
    if (surround)
    {
        SDL_AudioSpec deviceSpec{};
        if (!SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &deviceSpec, nullptr) || deviceSpec.channels < XAUDIO_NUM_CHANNELS)
            surround = false;
    }

    SDL_AudioSpec desired{};
    desired.freq = XAUDIO_SAMPLES_HZ;
    desired.format = SDL_AUDIO_F32;
    desired.channels = surround ? XAUDIO_NUM_CHANNELS : 2;
    g_audioStream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired, nullptr, nullptr);

    if (!g_audioStream)
        LOGFN_ERROR("Failed to open audio device: {}", SDL_GetError());

    g_downMixToStereo = !surround;
}

void XAudioInitializeSystem()
{
#ifdef _WIN32
    // Force wasapi on Windows.
    SDL_setenv_unsafe("SDL_AUDIODRIVER", "wasapi", true);
#endif

    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_STREAM_ROLE, "game");
    SDL_SetHint(SDL_HINT_APP_NAME, "reliberty");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, std::to_string(XAUDIO_NUM_SAMPLES).c_str());

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
    {
        LOGFN_ERROR("Failed to init audio subsystem: {}", SDL_GetError());
        return;
    }

    CreateAudioDevice();
}

static std::unique_ptr<std::thread> g_audioThread;
static volatile bool g_audioThreadShouldExit;

// Audio health stats (logged every 10 s): guest frames submitted, callbacks run, and how often
// the SDL queue ran dry (an audible gap) or was nearly empty.
static std::atomic<uint32_t> g_statSubmits, g_statCallbacks, g_statEmpty, g_statLow;
static std::atomic<uint64_t> g_statCallbackNs;

static void AudioThread()
{
    CrashReport::InitThread();
    using namespace std::chrono_literals;

    GuestThreadContext ctx(0);

    size_t channels = g_downMixToStereo ? 2 : XAUDIO_NUM_CHANNELS;

    while (!g_audioThreadShouldExit)
    {
        uint32_t queuedAudioSize = uint32_t(std::max(SDL_GetAudioStreamQueued(g_audioStream), 0));
        constexpr size_t MAX_LATENCY = 10;
        const size_t callbackAudioSize = channels * XAUDIO_NUM_SAMPLES * sizeof(float);

        if (queuedAudioSize == 0)
            g_statEmpty++;
        else if (queuedAudioSize < 2 * callbackAudioSize)
            g_statLow++;

        // The guest callback mixes and submits one frame synchronously. Calling it once per tick
        // can never make up for a late tick (the mixer costs ~2.5 ms of a 5.3 ms tick here), so the
        // queue drained to a frame or two and ran dry: audible gaps. Top it up to a target depth.
        static const size_t s_targetFrames = [] {
            const char* value = Debug::Get("AUDIO_TARGET_FRAMES");
            return value ? std::clamp<size_t>(strtoul(value, nullptr, 10), 1, 10) : size_t(8);
        }();
        size_t queuedFrames = queuedAudioSize / callbackAudioSize;
        for (uint32_t run = 0; run < 4 && (run == 0 ? queuedFrames <= MAX_LATENCY : queuedFrames < s_targetFrames); run++)
        {
            const auto t0 = std::chrono::steady_clock::now();
            XmaHw::Pump();
            ctx.ppcContext.r3.u32 = g_clientCallbackParam;
            g_clientCallback(ctx.ppcContext, g_memory.base);
            g_statCallbackNs += (std::chrono::steady_clock::now() - t0).count();
            g_statCallbacks++;
            queuedFrames = size_t(std::max(SDL_GetAudioStreamQueued(g_audioStream), 0)) / callbackAudioSize;
        }

        {
            static auto s_lastStats = std::chrono::steady_clock::now();
            const auto statNow = std::chrono::steady_clock::now();
            if (statNow - s_lastStats >= 10s)
            {
                const double secs = std::chrono::duration<double>(statNow - s_lastStats).count();
                const uint32_t callbacks = g_statCallbacks.exchange(0);
                LOGF_IMPL(Utility, "Audio", "stats: {:.1f} submits/s (need {:.1f}), {:.1f} callbacks/s avg {:.0f} us, queue empty {} low {}, queued {} frames",
                    g_statSubmits.exchange(0) / secs, double(XAUDIO_SAMPLES_HZ) / XAUDIO_NUM_SAMPLES, callbacks / secs,
                    callbacks ? g_statCallbackNs.exchange(0) / 1000.0 / callbacks : 0.0, g_statEmpty.exchange(0), g_statLow.exchange(0),
                    queuedAudioSize / callbackAudioSize);
                s_lastStats = statNow;
            }
        }

        auto now = std::chrono::steady_clock::now();
        constexpr auto INTERVAL = 1000000000ns * XAUDIO_NUM_SAMPLES / XAUDIO_SAMPLES_HZ;
        auto next = now + (INTERVAL - now.time_since_epoch() % INTERVAL);

        std::this_thread::sleep_for(std::chrono::floor<std::chrono::milliseconds>(next - now));

        while (std::chrono::steady_clock::now() < next)
            std::this_thread::yield();
    }
}

static void CreateAudioThread()
{
    if (g_audioStream)
        SDL_ResumeAudioStreamDevice(g_audioStream);
    g_audioThreadShouldExit = false;
    g_audioThread = std::make_unique<std::thread>(AudioThread);
}

void XAudioRegisterClient(PPCFunc* callback, uint32_t param)
{
    auto* pClientParam = static_cast<uint32_t*>(g_userHeap.Alloc(sizeof(param)));
    ByteSwapInplace(param);
    *pClientParam = param;
    g_clientCallbackParam = g_memory.MapVirtual(pClientParam);
    g_clientCallback = callback;

    CreateAudioThread();
}

void XAudioSubmitFrame(void* samples)
{
    g_statSubmits++;
    auto floatSamples = reinterpret_cast<be<float>*>(samples);
    auto volume = Config::MasterVolume.Value;

    if (Config::MuteOnFocusLost && !GameWindow::s_isFocused)
        volume = 0.0f;

    if (g_downMixToStereo)
    {
        // 0: left 1.0f, right 0.0f
        // 1: left 0.0f, right 1.0f
        // 2: left 0.75f, right 0.75f
        // 3: left 0.0f, right 0.0f
        // 4: left 1.0f, right 0.0f
        // 5: left 0.0f, right 1.0f

        std::array<float, 2 * XAUDIO_NUM_SAMPLES> audioFrames;

        for (size_t i = 0; i < XAUDIO_NUM_SAMPLES; i++)
        {
            float ch0 = floatSamples[0 * XAUDIO_NUM_SAMPLES + i];
            float ch1 = floatSamples[1 * XAUDIO_NUM_SAMPLES + i];
            float ch2 = floatSamples[2 * XAUDIO_NUM_SAMPLES + i];
            float ch3 = floatSamples[3 * XAUDIO_NUM_SAMPLES + i];
            float ch4 = floatSamples[4 * XAUDIO_NUM_SAMPLES + i];
            float ch5 = floatSamples[5 * XAUDIO_NUM_SAMPLES + i];

            float samp0 = (ch0 + ch2 * 0.75f + ch4) * volume;
            float samp1 = (ch1 + ch2 * 0.75f + ch5) * volume;

            audioFrames[i * 2 + 0] = isnan(samp0) ? 0.0f : samp0;
            audioFrames[i * 2 + 1] = isnan(samp1) ? 0.0f : samp1;
        }

        // RELIBERTY_AUDIO_DUMP=<file>: raw interleaved stereo float32 of the final mix (debugging).
        static FILE* s_dump = [] { const char* path = Debug::Get("AUDIO_DUMP"); return path ? fopen(path, "wb") : nullptr; }();
        if (s_dump != nullptr)
            fwrite(audioFrames.data(), sizeof(audioFrames), 1, s_dump);

        SDL_PutAudioStreamData(g_audioStream, &audioFrames, sizeof(audioFrames));
    }
    else
    {
        std::array<float, XAUDIO_NUM_CHANNELS * XAUDIO_NUM_SAMPLES> audioFrames;

        for (size_t i = 0; i < XAUDIO_NUM_SAMPLES; i++)
        {
            for (size_t j = 0; j < XAUDIO_NUM_CHANNELS; j++)
            {
                float samp = floatSamples[j * XAUDIO_NUM_SAMPLES + i] * volume;
                audioFrames[i * XAUDIO_NUM_CHANNELS + j] = isnan(samp) ? 0.0f : samp;
            }
        }

        SDL_PutAudioStreamData(g_audioStream, &audioFrames, sizeof(audioFrames));
    }
}

void XAudioConfigValueChangedCallback(IConfigDef* configDef)
{
    if (configDef == &Config::ChannelConfiguration)
    {
        if (g_audioThread->joinable())
        {
            g_audioThreadShouldExit = true;
            g_audioThread->join();
        }

        CreateAudioDevice();
        CreateAudioThread();
    }
}
