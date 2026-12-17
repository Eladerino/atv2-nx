// ATV2 Switch host layer: real implementation of the raylib 5.5 surface the
// ps2x runtime uses (see switch/raylib.h), backed by SDL2 from the devkitPro
// portlibs plus libnx. Replaces switch/raylib_stub.cpp for the host build.
//
// Subsystems:
//  - Window/present: SDL window + accelerated renderer (software fallback),
//    streaming RGBA textures, DrawTexturePro via SDL_RenderCopyExF.
//    EndDrawing presents and enforces the SetTargetFPS pacing, mirroring
//    raylib's desktop behaviour.
//  - deko3d presenter (atv2.ini sdl_renderer=deko, DEKO build): replaces
//    SDL's video path entirely. A deko3d device + graphics queue +
//    swapchain on the default native window; the CPU GS framebuffer is
//    written into a pitch-linear deko image and scaled onto the swapchain
//    image with the 2D-engine blit (dkCmdBufBlitImage) -- no shaders, no
//    SDL window/renderer, no Mesa/EGL in this mode. SDL stays in use for
//    the gamepad and audio only. Same EndDrawing pacing contract.
//  - Input: SDL GameController (Switch Pro / Joy-Con via SDL's Switch
//    driver) published as a mutex-guarded snapshot, because the runtime
//    polls pad state from the guest thread while SDL events are pumped on
//    the present thread. Keyboard queries always report "not down" (no
//    keyboard on the console; the runtime's keyboard pad fallback simply
//    never fires).
//  - Audio: ONE SDL audio device (48 kHz S16 stereo) with a small software
//    mixer. The mixer's first source is the runtime's SPU2 AudioStream
//    (callback-driven, exactly raylib's model); one-shot Sound objects
//    (WAV, from ps2_audio.cpp) are mixed on top with pitch/volume.
//  - Images: GenImageColor / BMP load / BMP export / format conversion to
//    RGBA8. Non-BMP image files fail soft (null image), which the texture
//    replacement caller already guards against.
//  - CompressData/DecompressData: raw DEFLATE via zlib, matching the
//    contract Atv2SuzukiDz400 documents ("raylib's raw DEFLATE").

#include "raylib.h"

#include "atv2_diag.h"

#include <SDL2/SDL.h>
#include <deko3d.h>
#include <zlib.h>
#include <switch.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace
{
    // ------------------------------------------------------------------
    // Window / renderer state
    // ------------------------------------------------------------------
    SDL_Window *g_window = nullptr;
    SDL_Renderer *g_renderer = nullptr;
    int g_screenW = 1280;
    int g_screenH = 720;
    int g_targetFps = 60;
    Uint64 g_lastFrameTicks = 0;
    bool g_shouldClose = false;

    struct TextureRecord
    {
        SDL_Texture *tex = nullptr;
        int width = 0;
        int height = 0;
        // deko3d presenter: pitch-linear source image the runtime's pixels
        // are written into directly (CPU-visible memory), blitted to the
        // swapchain in EndDrawing. Unused (null) in the SDL modes.
        DkImage dkImage{};
        DkMemBlock dkBlock = nullptr;
        uint8_t *dkCpuAddr = nullptr;
        uint32_t dkStride = 0; // bytes per row in the pitch-linear image
        bool dkLinear = true;  // blit filter: true = linear, false = nearest
    };
    std::vector<TextureRecord> g_textures; // index + 1 == Texture2D.id

    // ------------------------------------------------------------------
    // deko3d presenter state (sdl_renderer=deko)
    // ------------------------------------------------------------------
    constexpr int kDekoFbNum = 3; // TRIAGE6: 3 images (SPM pattern) - a 2-image chain starves dequeue when the producer outruns the 60 Hz consumer
    constexpr int kDekoFbWidth = 1280;
    constexpr int kDekoFbHeight = 720;
    constexpr uint32_t kDekoCmdMemSize = 64 * 1024;
    bool g_dekoMode = false;
    bool g_dekoReady = false;
    DkDevice g_dkDevice = nullptr;
    DkQueue g_dkQueue = nullptr;
    DkMemBlock g_dkFbBlock = nullptr;
    DkImage g_dkFramebuffers[kDekoFbNum];
    DkSwapchain g_dkSwapchain = nullptr;
    DkMemBlock g_dkCmdBlock = nullptr;
    DkCmdBuf g_dkCmdbuf = nullptr;
    Color g_dekoClear{0, 0, 0, 255};
    std::chrono::steady_clock::time_point g_dekoLastFrame{};

    // The runtime draws exactly one texture per frame (the GS framebuffer,
    // letterboxed); DrawTexturePro records it, EndDrawing executes it.
    struct DekoDraw
    {
        bool pending = false;
        unsigned int texId = 0;
        Rectangle src{};
        Rectangle dst{};
    };
    DekoDraw g_dekoDraw;

    void dekoLogFail(const char *what)
    {
        std::fprintf(stderr, "[host] deko presenter: %s failed; video disabled, game continues\n", what);
        char buf[160];
        std::snprintf(buf, sizeof(buf), "[host] deko presenter: %s failed; video disabled", what);
        atv2HostLog(buf);
    }

    bool dekoCreateTextureImage(TextureRecord &rec, int width, int height)
    {
        DkImageLayoutMaker layoutMaker;
        dkImageLayoutMakerDefaults(&layoutMaker, g_dkDevice);
        layoutMaker.flags = DkImageFlags_PitchLinear | DkImageFlags_Usage2DEngine;
        layoutMaker.format = DkImageFormat_RGBA8_Unorm;
        layoutMaker.dimensions[0] = static_cast<uint32_t>(width);
        layoutMaker.dimensions[1] = static_cast<uint32_t>(height);
        // TRIAGE3 fix: dkImageLayoutMakerDefaults leaves pitchStride = 0,
        // and for PitchLinear images the layout takes its stride (and its
        // total size) from that field verbatim: stride 0 made the layout
        // size 0, the memblock was created with size 0, nvMapCreate failed
        // inside MemBlock::initialize, and dkMemBlockCreate raised
        // DkResult_Fail into diagAbortWithResult (the BOOT2 deko arm's
        // User Break, Result 0x367). Set a real pitch: width*4 rounded up
        // to 64 bytes (Tegra linear-pitch granularity).
        layoutMaker.pitchStride = (static_cast<uint32_t>(width) * 4u + 63u) & ~63u;
        DkImageLayout layout;
        dkImageLayoutInitialize(&layout, &layoutMaker);
        const uint64_t size = dkImageLayoutGetSize(&layout);
        const uint32_t align = dkImageLayoutGetAlignment(&layout);
        {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "tex: deko layout done size=%llu stride=%u align=%u",
                          static_cast<unsigned long long>(size), layoutMaker.pitchStride, align);
            atv2HostLog(buf);
        }
        if (size == 0)
        {
            dekoLogFail("texture image layout size 0");
            return false;
        }
        const uint64_t blockSize = (size + align - 1) & ~static_cast<uint64_t>(align - 1);

        DkMemBlockMaker blockMaker;
        dkMemBlockMakerDefaults(&blockMaker, g_dkDevice, static_cast<uint32_t>(blockSize));
        blockMaker.flags = DkMemBlockFlags_CpuCached | DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        rec.dkBlock = dkMemBlockCreate(&blockMaker);
        if (!rec.dkBlock)
            return false;
        atv2Stage("tex: deko memblock create done");
        dkImageInitialize(&rec.dkImage, &layout, rec.dkBlock, 0);
        atv2Stage("tex: deko image init done");
        rec.dkCpuAddr = static_cast<uint8_t *>(dkMemBlockGetCpuAddr(rec.dkBlock));
        if (!rec.dkCpuAddr)
            return false;
        atv2Stage("tex: deko map done");
        // Pitch-linear size is stride*height exactly; derive the stride and
        // log it once (the first texture is the GS framebuffer).
        rec.dkStride = (height > 0 && (size % static_cast<uint64_t>(height)) == 0)
                           ? static_cast<uint32_t>(size / static_cast<uint64_t>(height))
                           : static_cast<uint32_t>(width) * 4u;
        static bool s_strideLogged = false;
        if (!s_strideLogged)
        {
            s_strideLogged = true;
            char buf[128];
            std::snprintf(buf, sizeof(buf), "[host] deko texture image %dx%d stride=%u size=%llu",
                          width, height, rec.dkStride, static_cast<unsigned long long>(size));
            atv2HostLog(buf);
        }
        return true;
    }

    void dekoDestroyTextureImage(TextureRecord &rec)
    {
        if (rec.dkBlock)
            dkMemBlockDestroy(rec.dkBlock);
        rec.dkBlock = nullptr;
        rec.dkCpuAddr = nullptr;
        rec.dkStride = 0;
    }

    bool dekoInitPresenter()
    {
        atv2Stage("deko: device create begin");
        DkDeviceMaker deviceMaker;
        dkDeviceMakerDefaults(&deviceMaker);
        g_dkDevice = dkDeviceCreate(&deviceMaker);
        if (!g_dkDevice)
        {
            dekoLogFail("dkDeviceCreate");
            return false;
        }
        atv2Stage("deko: device create done");

        DkQueueMaker queueMaker;
        dkQueueMakerDefaults(&queueMaker, g_dkDevice);
        queueMaker.flags = DkQueueFlags_Graphics;
        g_dkQueue = dkQueueCreate(&queueMaker);
        if (!g_dkQueue)
        {
            dekoLogFail("dkQueueCreate");
            return false;
        }

        atv2Stage("deko: swapchain create begin");
        DkImageLayoutMaker layoutMaker;
        dkImageLayoutMakerDefaults(&layoutMaker, g_dkDevice);
        layoutMaker.flags = DkImageFlags_UsageRender | DkImageFlags_UsagePresent | DkImageFlags_Usage2DEngine;
        layoutMaker.format = DkImageFormat_RGBA8_Unorm;
        layoutMaker.dimensions[0] = kDekoFbWidth;
        layoutMaker.dimensions[1] = kDekoFbHeight;
        DkImageLayout fbLayout;
        dkImageLayoutInitialize(&fbLayout, &layoutMaker);
        const uint64_t fbSize = dkImageLayoutGetSize(&fbLayout);
        const uint32_t fbAlign = dkImageLayoutGetAlignment(&fbLayout);
        const uint64_t fbStride = (fbSize + fbAlign - 1) & ~static_cast<uint64_t>(fbAlign - 1);

        DkMemBlockMaker blockMaker;
        dkMemBlockMakerDefaults(&blockMaker, g_dkDevice, static_cast<uint32_t>(fbStride * kDekoFbNum));
        blockMaker.flags = DkMemBlockFlags_GpuCached | DkMemBlockFlags_Image;
        g_dkFbBlock = dkMemBlockCreate(&blockMaker);
        if (!g_dkFbBlock)
        {
            dekoLogFail("framebuffer dkMemBlockCreate");
            return false;
        }
        DkImage const *fbImages[kDekoFbNum];
        for (int i = 0; i < kDekoFbNum; ++i)
        {
            dkImageInitialize(&g_dkFramebuffers[i], &fbLayout, g_dkFbBlock,
                              static_cast<uint32_t>(i * fbStride));
            fbImages[i] = &g_dkFramebuffers[i];
        }
        DkSwapchainMaker swapchainMaker;
        dkSwapchainMakerDefaults(&swapchainMaker, g_dkDevice, nwindowGetDefault(), fbImages, kDekoFbNum);
        g_dkSwapchain = dkSwapchainCreate(&swapchainMaker);
        if (!g_dkSwapchain)
        {
            dekoLogFail("dkSwapchainCreate");
            return false;
        }
        dkSwapchainSetSwapInterval(g_dkSwapchain, 1); // TRIAGE6: explicit vsync swap interval (SPM pattern; was never set)
        atv2Stage("deko: swapchain create done");

        dkMemBlockMakerDefaults(&blockMaker, g_dkDevice, kDekoCmdMemSize);
        blockMaker.flags = DkMemBlockFlags_CpuUncached | DkMemBlockFlags_GpuCached;
        g_dkCmdBlock = dkMemBlockCreate(&blockMaker);
        if (!g_dkCmdBlock)
        {
            dekoLogFail("cmdbuf dkMemBlockCreate");
            return false;
        }
        DkCmdBufMaker cmdbufMaker;
        dkCmdBufMakerDefaults(&cmdbufMaker, g_dkDevice);
        g_dkCmdbuf = dkCmdBufCreate(&cmdbufMaker);
        if (!g_dkCmdbuf)
        {
            dekoLogFail("dkCmdBufCreate");
            return false;
        }
        dkCmdBufAddMemory(g_dkCmdbuf, g_dkCmdBlock, 0, kDekoCmdMemSize);

        g_screenW = kDekoFbWidth;
        g_screenH = kDekoFbHeight;
        g_dekoReady = true;
        atv2HostLog("[host] deko presenter up: 1280x720 (2D-engine blit, no SDL video)");
        return true;
    }

    void dekoTeardownPresenter()
    {
        if (g_dkQueue)
            dkQueueWaitIdle(g_dkQueue);
        if (g_dkQueue)
            dkQueueDestroy(g_dkQueue);
        if (g_dkCmdbuf)
            dkCmdBufDestroy(g_dkCmdbuf);
        if (g_dkCmdBlock)
            dkMemBlockDestroy(g_dkCmdBlock);
        if (g_dkSwapchain)
            dkSwapchainDestroy(g_dkSwapchain);
        if (g_dkFbBlock)
            dkMemBlockDestroy(g_dkFbBlock);
        if (g_dkDevice)
            dkDeviceDestroy(g_dkDevice);
        g_dkQueue = nullptr;
        g_dkCmdbuf = nullptr;
        g_dkCmdBlock = nullptr;
        g_dkSwapchain = nullptr;
        g_dkFbBlock = nullptr;
        g_dkDevice = nullptr;
        g_dekoReady = false;
    }

    void dekoPresent()
    {
        if (!g_dekoReady)
            return;
        static bool s_firstPresent = true;
        static unsigned s_dekoPresentCount = 0;
        const unsigned presentNo = ++s_dekoPresentCount;
        const bool bracket = (presentNo == 2 || presentNo == 61 || presentNo == 121 ||
                              presentNo == 181 || presentNo == 241);
        if (s_firstPresent)
            atv2Stage("deko: first present begin");
        if (bracket)
        {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "deko: present %u acquire begin", presentNo);
            atv2HostLog(buf);
        }

        const int slot = dkQueueAcquireImage(g_dkQueue, g_dkSwapchain);
        if (bracket)
        {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "deko: present %u acquire done slot=%d", presentNo, slot);
            atv2HostLog(buf);
        }
        DkImageView fbView;
        dkImageViewDefaults(&fbView, &g_dkFramebuffers[slot]);
        dkCmdBufBindRenderTarget(g_dkCmdbuf, &fbView, nullptr);
        dkCmdBufClearColorFloat(g_dkCmdbuf, 0, DkColorMask_RGBA,
                                g_dekoClear.r / 255.0f, g_dekoClear.g / 255.0f,
                                g_dekoClear.b / 255.0f, g_dekoClear.a / 255.0f);
        if (g_dekoDraw.pending && g_dekoDraw.texId >= 1 &&
            g_dekoDraw.texId <= g_textures.size())
        {
            TextureRecord &rec = g_textures[g_dekoDraw.texId - 1];
            if (rec.dkBlock)
            {
                DkImageView srcView;
                dkImageViewDefaults(&srcView, &rec.dkImage);
                const DkImageRect srcRect{
                    static_cast<uint32_t>(std::max(0.0f, g_dekoDraw.src.x)),
                    static_cast<uint32_t>(std::max(0.0f, g_dekoDraw.src.y)), 0,
                    static_cast<uint32_t>(std::max(1.0f, g_dekoDraw.src.width)),
                    static_cast<uint32_t>(std::max(1.0f, g_dekoDraw.src.height)), 1};
                const DkImageRect dstRect{
                    static_cast<uint32_t>(std::max(0.0f, g_dekoDraw.dst.x)),
                    static_cast<uint32_t>(std::max(0.0f, g_dekoDraw.dst.y)), 0,
                    static_cast<uint32_t>(std::max(1.0f, g_dekoDraw.dst.width)),
                    static_cast<uint32_t>(std::max(1.0f, g_dekoDraw.dst.height)), 1};
                const uint32_t flags = rec.dkLinear ? DkBlitFlag_FilterLinear : DkBlitFlag_FilterNearest;
                dkCmdBufBlitImage(g_dkCmdbuf, &srcView, &srcRect, &fbView, &dstRect, flags, 0);
            }
        }
        const DkCmdList list = dkCmdBufFinishList(g_dkCmdbuf);
        dkQueueSubmitCommands(g_dkQueue, list);
        dkQueuePresentImage(g_dkQueue, g_dkSwapchain, slot);
        // Serialised presenter: wait for the queue to drain before the
        // command memory is reused. At the 60 fps pacing target this costs
        // nothing measurable and keeps the command lifecycle trivially safe.
        dkQueueWaitIdle(g_dkQueue);
        dkCmdBufClear(g_dkCmdbuf);
        g_dekoDraw.pending = false;

        if (s_firstPresent)
        {
            s_firstPresent = false;
            atv2Stage("deko: first present done");
        }
        if (bracket || (presentNo % 60) == 0)
        {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "deko: present %u done slot=%d last=present", presentNo, slot);
            atv2HostLog(buf);
        }
    }

    // ------------------------------------------------------------------
    // Input snapshot (published by the present thread, read by any thread)
    // ------------------------------------------------------------------
    SDL_GameController *g_controller = nullptr;
    struct InputSnapshot
    {
        bool buttons[32] = {};
        bool buttonsPrev[32] = {};
        float axes[8] = {};
        bool controllerPresent = false;
    };
    InputSnapshot g_input;
    std::mutex g_inputMutex;

    void openController()
    {
        if (g_controller)
            return;
        for (int i = 0; i < SDL_NumJoysticks(); ++i)
        {
            if (SDL_IsGameController(i))
            {
                g_controller = SDL_GameControllerOpen(i);
                if (g_controller)
                    return;
            }
        }
    }

    bool rawButton(int raylibButton)
    {
        if (!g_controller)
            return false;
        switch (raylibButton)
        {
        case GAMEPAD_BUTTON_LEFT_FACE_UP: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_DPAD_UP) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_RIGHT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_DOWN: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_DPAD_DOWN) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_LEFT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_DPAD_LEFT) != 0;
        case GAMEPAD_BUTTON_RIGHT_FACE_UP: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_Y) != 0;
        case GAMEPAD_BUTTON_RIGHT_FACE_RIGHT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_B) != 0;
        case GAMEPAD_BUTTON_RIGHT_FACE_DOWN: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_A) != 0;
        case GAMEPAD_BUTTON_RIGHT_FACE_LEFT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_X) != 0;
        case GAMEPAD_BUTTON_LEFT_TRIGGER_1: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) != 0;
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_1: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) != 0;
        case GAMEPAD_BUTTON_LEFT_TRIGGER_2: return SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8192;
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_2: return SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8192;
        case GAMEPAD_BUTTON_MIDDLE_LEFT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_BACK) != 0;
        case GAMEPAD_BUTTON_MIDDLE_RIGHT: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_START) != 0;
        case GAMEPAD_BUTTON_MIDDLE: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_GUIDE) != 0;
        case GAMEPAD_BUTTON_LEFT_THUMB: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_LEFTSTICK) != 0;
        case GAMEPAD_BUTTON_RIGHT_THUMB: return SDL_GameControllerGetButton(g_controller, SDL_CONTROLLER_BUTTON_RIGHTSTICK) != 0;
        default: return false;
        }
    }

    float rawAxis(int raylibAxis)
    {
        if (!g_controller)
            return 0.0f;
        auto norm = [](Sint16 v) { return v < 0 ? v / 32768.0f : v / 32767.0f; };
        switch (raylibAxis)
        {
        case GAMEPAD_AXIS_LEFT_X: return norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_LEFTX));
        case GAMEPAD_AXIS_LEFT_Y: return norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_LEFTY));
        case GAMEPAD_AXIS_RIGHT_X: return norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_RIGHTX));
        case GAMEPAD_AXIS_RIGHT_Y: return norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_RIGHTY));
        case GAMEPAD_AXIS_LEFT_TRIGGER:
        {
            const float v = norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
            return v < 0.0f ? 0.0f : v;
        }
        case GAMEPAD_AXIS_RIGHT_TRIGGER:
        {
            const float v = norm(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
            return v < 0.0f ? 0.0f : v;
        }
        default: return 0.0f;
        }
    }

    // Called on the present thread (BeginDrawing): pump SDL events and
    // publish a fresh input snapshot.
    void pumpAndPublishInput()
    {
        SDL_Event ev;
        while (SDL_PollEvent(&ev))
        {
            if (ev.type == SDL_QUIT)
                g_shouldClose = true;
            else if (ev.type == SDL_CONTROLLERDEVICEADDED)
                openController();
            else if (ev.type == SDL_CONTROLLERDEVICEREMOVED)
            {
                if (g_controller && SDL_GameControllerGetJoystick(g_controller) &&
                    SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_controller)) == ev.cdevice.which)
                {
                    SDL_GameControllerClose(g_controller);
                    g_controller = nullptr;
                }
            }
        }
        if (!appletMainLoop())
            g_shouldClose = true;

        InputSnapshot next;
        next.controllerPresent = g_controller != nullptr;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            next.buttonsPrev[0] = g_input.buttons[0]; // silence partial-copy warnings conceptually; full copy below
            std::memcpy(next.buttonsPrev, g_input.buttons, sizeof(next.buttonsPrev));
        }
        for (int b = 0; b < 32; ++b)
            next.buttons[b] = rawButton(b);
        for (int a = 0; a < 8; ++a)
            next.axes[a] = rawAxis(a);
        std::lock_guard<std::mutex> lock(g_inputMutex);
        g_input = next;
    }

    // ------------------------------------------------------------------
    // Audio: one SDL device, tiny software mixer
    // ------------------------------------------------------------------
    constexpr int kAudioFreq = 48000;
    SDL_AudioDeviceID g_audioDevice = 0;
    bool g_audioReady = false;

    struct StreamState
    {
        AudioCallback callback = nullptr;
        bool playing = false;
        unsigned int sampleRate = 48000;
        unsigned int channels = 2;
    };
    StreamState *g_streamState = nullptr; // the runtime uses exactly one stream (SPU2)

    struct SoundState
    {
        std::vector<int16_t> pcm; // interleaved stereo S16 @ 48 kHz
        uint32_t frameCount = 0;
        double cursor = 0.0; // in frames
        float pitch = 1.0f;
        float volume = 1.0f;
        bool playing = false;
    };
    std::vector<SoundState *> g_liveSounds;
    std::mutex g_audioMutex;

    void mixInto(int32_t *mix, const int16_t *src, uint32_t frames, float volume)
    {
        for (uint32_t i = 0; i < frames * 2u; ++i)
            mix[i] += static_cast<int32_t>(src[i] * volume);
    }

    void audioCallback(void *, Uint8 *out, int len)
    {
        const uint32_t frames = static_cast<uint32_t>(len) / 4u; // S16 stereo
        std::vector<int32_t> mix(frames * 2u, 0);
        std::vector<int16_t> streamBuf;

        StreamState *stream = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_audioMutex);
            stream = g_streamState;
        }
        if (stream && stream->playing && stream->callback)
        {
            streamBuf.assign(frames * 2u, 0);
            // raylib's model: the callback fills `frames` frames of the
            // stream's own format (SPU2: 48 kHz S16 stereo == device format).
            stream->callback(streamBuf.data(), frames);
            mixInto(mix.data(), streamBuf.data(), frames, 1.0f);
        }

        {
            std::lock_guard<std::mutex> lock(g_audioMutex);
            for (SoundState *s : g_liveSounds)
            {
                if (!s || !s->playing)
                    continue;
                for (uint32_t f = 0; f < frames; ++f)
                {
                    const uint32_t idx = static_cast<uint32_t>(s->cursor);
                    if (idx >= s->frameCount)
                    {
                        s->playing = false;
                        break;
                    }
                    // Linear interpolation between frames for pitch playback.
                    const uint32_t idx2 = std::min(idx + 1, s->frameCount - 1);
                    const float frac = static_cast<float>(s->cursor - idx);
                    for (int ch = 0; ch < 2; ++ch)
                    {
                        const float a = s->pcm[idx * 2u + ch];
                        const float b = s->pcm[idx2 * 2u + ch];
                        mix[f * 2u + ch] += static_cast<int32_t>((a + (b - a) * frac) * s->volume);
                    }
                    s->cursor += s->pitch;
                }
            }
        }

        int16_t *dst = reinterpret_cast<int16_t *>(out);
        for (uint32_t i = 0; i < frames * 2u; ++i)
            dst[i] = static_cast<int16_t>(std::clamp(mix[i], -32768, 32767));
    }

    SoundState *soundState(Sound sound)
    {
        return sound.stream.buffer ? reinterpret_cast<SoundState *>(sound.stream.buffer) : nullptr;
    }

    // ------------------------------------------------------------------
    // Image helpers
    // ------------------------------------------------------------------
    int bytesPerPixel(int format)
    {
        switch (format)
        {
        case PIXELFORMAT_UNCOMPRESSED_GRAYSCALE: return 1;
        case PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA: return 2;
        case PIXELFORMAT_UNCOMPRESSED_R5G6B5:
        case PIXELFORMAT_UNCOMPRESSED_R5G5B5A1:
        case PIXELFORMAT_UNCOMPRESSED_R4G4B4A4: return 2;
        case PIXELFORMAT_UNCOMPRESSED_R8G8B8: return 3;
        case PIXELFORMAT_UNCOMPRESSED_R8G8B8A8: return 4;
        default: return 4;
        }
    }

    // Convert any supported uncompressed format to RGBA8 in a fresh buffer.
    unsigned char *toRgba(const Image &img)
    {
        const int count = img.width * img.height;
        unsigned char *out = static_cast<unsigned char *>(std::malloc(static_cast<size_t>(count) * 4u));
        if (!out)
            return nullptr;
        const unsigned char *src = static_cast<const unsigned char *>(img.data);
        for (int i = 0; i < count; ++i)
        {
            unsigned char r = 255, g = 255, b = 255, a = 255;
            switch (img.format)
            {
            case PIXELFORMAT_UNCOMPRESSED_GRAYSCALE:
                r = g = b = src[i];
                break;
            case PIXELFORMAT_UNCOMPRESSED_GRAY_ALPHA:
                r = g = b = src[i * 2];
                a = src[i * 2 + 1];
                break;
            case PIXELFORMAT_UNCOMPRESSED_R8G8B8:
                r = src[i * 3]; g = src[i * 3 + 1]; b = src[i * 3 + 2];
                break;
            case PIXELFORMAT_UNCOMPRESSED_R8G8B8A8:
                r = src[i * 4]; g = src[i * 4 + 1]; b = src[i * 4 + 2]; a = src[i * 4 + 3];
                break;
            case PIXELFORMAT_UNCOMPRESSED_R5G6B5:
            {
                const uint16_t v = static_cast<uint16_t>(src[i * 2] | (src[i * 2 + 1] << 8));
                r = static_cast<unsigned char>(((v >> 11) & 31) * 255 / 31);
                g = static_cast<unsigned char>(((v >> 5) & 63) * 255 / 63);
                b = static_cast<unsigned char>((v & 31) * 255 / 31);
                break;
            }
            case PIXELFORMAT_UNCOMPRESSED_R5G5B5A1:
            {
                const uint16_t v = static_cast<uint16_t>(src[i * 2] | (src[i * 2 + 1] << 8));
                r = static_cast<unsigned char>(((v >> 11) & 31) * 255 / 31);
                g = static_cast<unsigned char>(((v >> 6) & 31) * 255 / 31);
                b = static_cast<unsigned char>(((v >> 1) & 31) * 255 / 31);
                a = (v & 1) ? 255 : 0;
                break;
            }
            case PIXELFORMAT_UNCOMPRESSED_R4G4B4A4:
            {
                const uint16_t v = static_cast<uint16_t>(src[i * 2] | (src[i * 2 + 1] << 8));
                r = static_cast<unsigned char>(((v >> 12) & 15) * 17);
                g = static_cast<unsigned char>(((v >> 8) & 15) * 17);
                b = static_cast<unsigned char>(((v >> 4) & 15) * 17);
                a = static_cast<unsigned char>((v & 15) * 17);
                break;
            }
            default:
                break;
            }
            out[i * 4] = r; out[i * 4 + 1] = g; out[i * 4 + 2] = b; out[i * 4 + 3] = a;
        }
        return out;
    }
} // namespace

extern "C"
{
    // ------------------------------------------------------------------
    // Window
    // ------------------------------------------------------------------
    void SetConfigFlags(unsigned int) {}

    void InitWindow(int width, int height, const char *title)
    {
        if (g_atv2DiagConfig.sdlRenderer == 2)
        {
            std::fprintf(stderr, "[host] renderer off by atv2.ini; skipping window/renderer\n");
            atv2HostLog("[host] renderer off by atv2.ini; skipping window/renderer");
            return;
        }
        if (g_atv2DiagConfig.sdlRenderer == 3)
        {
            // deko3d presenter: SDL video is NOT initialised in this mode
            // (no SDL_CreateWindow / SDL_CreateRenderer anywhere on this
            // path); SDL is brought up for the gamecontroller only, audio
            // initialises itself separately in InitAudioDevice.
            g_dekoMode = true;
            atv2Stage("raylib: InitWindow begin (deko)");
            if (SDL_Init(SDL_INIT_GAMECONTROLLER) != 0)
                std::fprintf(stderr, "[host] SDL_Init(gamecontroller) failed: %s\n", SDL_GetError());
            dekoInitPresenter(); // log-and-continue on failure, like the SDL path
            openController();
            g_dekoLastFrame = std::chrono::steady_clock::now();
            atv2Stage("raylib: InitWindow done (deko)");
            return;
        }
        atv2Stage("raylib: InitWindow begin");
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER) != 0)
        {
            std::fprintf(stderr, "[host] SDL_Init failed: %s\n", SDL_GetError());
            return;
        }
        g_window = SDL_CreateWindow(title ? title : "ATV2",
                                    SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                    width, height, 0);
        if (!g_window)
        {
            std::fprintf(stderr, "[host] SDL_CreateWindow failed: %s\n", SDL_GetError());
            return;
        }
        if (g_atv2DiagConfig.sdlRenderer == 1)
        {
            g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
            if (g_renderer)
                atv2HostLog("[host] software renderer created (atv2.ini sdl_renderer=software)");
        }
        else
        {
            g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
            if (!g_renderer)
            {
                std::fprintf(stderr, "[host] accelerated renderer failed (%s); using software\n", SDL_GetError());
                g_renderer = SDL_CreateRenderer(g_window, -1, SDL_RENDERER_SOFTWARE);
            }
        }
        if (g_renderer)
        {
            int ow = 0, oh = 0;
            SDL_GetRendererOutputSize(g_renderer, &ow, &oh);
            if (ow > 0 && oh > 0)
            {
                g_screenW = ow;
                g_screenH = oh;
            }
        }
        openController();
        g_lastFrameTicks = SDL_GetTicks64();
        std::fprintf(stderr, "[host] window up: %dx%d\n", g_screenW, g_screenH);
        {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "[host] window up: %dx%d", g_screenW, g_screenH);
            atv2HostLog(buf);
        }
        atv2Stage("raylib: InitWindow done");
    }

    void CloseWindow(void)
    {
        if (g_dekoMode)
        {
            for (auto &rec : g_textures)
                dekoDestroyTextureImage(rec);
            g_textures.clear();
            if (g_controller)
            {
                SDL_GameControllerClose(g_controller);
                g_controller = nullptr;
            }
            dekoTeardownPresenter();
            SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
            return;
        }
        for (auto &rec : g_textures)
            if (rec.tex)
                SDL_DestroyTexture(rec.tex);
        g_textures.clear();
        if (g_controller)
        {
            SDL_GameControllerClose(g_controller);
            g_controller = nullptr;
        }
        if (g_renderer)
            SDL_DestroyRenderer(g_renderer);
        if (g_window)
            SDL_DestroyWindow(g_window);
        g_renderer = nullptr;
        g_window = nullptr;
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER);
    }

    bool WindowShouldClose(void)
    {
        if (!appletMainLoop())
            return true;
        return g_shouldClose;
    }

    bool IsWindowReady(void) { return g_dekoMode ? g_dekoReady : (g_window != nullptr && g_renderer != nullptr); }
    void SetWindowSize(int, int) {}
    void SetWindowPosition(int, int) {}
    int GetMonitorWidth(int) { return g_screenW; }
    int GetMonitorHeight(int) { return g_screenH; }
    int GetCurrentMonitor(void) { return 0; }
    int GetScreenWidth(void) { return g_screenW; }
    int GetScreenHeight(void) { return g_screenH; }
    void SetTargetFPS(int fps) { if (fps > 0) g_targetFps = fps; }

    void BeginDrawing(void)
    {
        pumpAndPublishInput();
    }

    void EndDrawing(void)
    {
        if (g_dekoMode)
        {
            atvTimelineRecord(46u, 0u, 0u); // deko11: deko present incl. dkQueueWaitIdle
            dekoPresent();
            atvTimelineRecord(46u, 1u, 0u);
            // Same SetTargetFPS pacing contract as the SDL path, on a
            // chrono clock (SDL's timer is not relied on in deko mode).
            if (g_targetFps > 0)
            {
                const auto frameDur = std::chrono::microseconds(1000000 / g_targetFps); // TRIAGE6: was milliseconds(1000/fps)=16ms=62.5fps, outrunning the 60 Hz consumer
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = now - g_dekoLastFrame;
                if (elapsed < frameDur)
                {
                    atvTimelineRecord(45u, 0u, 0u); // deko11: pacing sleep
                    std::this_thread::sleep_for(frameDur - elapsed);
                    atvTimelineRecord(45u, 1u, 0u);
                }
            }
            g_dekoLastFrame = std::chrono::steady_clock::now();
            return;
        }
        if (g_renderer)
        {
            static bool s_firstPresent = true;
            if (s_firstPresent)
                atv2Stage("raylib: first SDL_RenderPresent begin");
            SDL_RenderPresent(g_renderer);
            if (s_firstPresent)
            {
                s_firstPresent = false;
                atv2Stage("raylib: first SDL_RenderPresent done");
            }
        }
        // raylib paces frames in EndDrawing to the SetTargetFPS target.
        if (g_targetFps > 0)
        {
            const Uint64 frameMs = 1000u / static_cast<Uint64>(g_targetFps);
            const Uint64 now = SDL_GetTicks64();
            const Uint64 elapsed = now - g_lastFrameTicks;
            if (elapsed < frameMs)
                SDL_Delay(static_cast<Uint32>(frameMs - elapsed));
        }
        g_lastFrameTicks = SDL_GetTicks64();
    }

    void ClearBackground(Color color)
    {
        if (g_dekoMode)
        {
            g_dekoClear = color; // applied to the swapchain image in dekoPresent
            return;
        }
        if (!g_renderer)
            return;
        SDL_SetRenderDrawColor(g_renderer, color.r, color.g, color.b, color.a);
        SDL_RenderClear(g_renderer);
    }

    void DrawTexturePro(Texture2D texture, Rectangle source, Rectangle dest, Vector2, float rotation, Color tint)
    {
        if (g_dekoMode)
        {
            // Recorded and executed by dekoPresent in EndDrawing. The
            // runtime's present loop always passes rotation 0 and WHITE;
            // the 2D-engine blit has no rotation/tint, and none is needed.
            if (texture.id == 0 || texture.id > g_textures.size())
                return;
            g_dekoDraw.pending = true;
            g_dekoDraw.texId = texture.id;
            g_dekoDraw.src = source;
            g_dekoDraw.dst = dest;
            return;
        }
        if (!g_renderer || texture.id == 0 || texture.id > g_textures.size())
            return;
        TextureRecord &rec = g_textures[texture.id - 1];
        if (!rec.tex)
            return;
        SDL_SetTextureColorMod(rec.tex, tint.r, tint.g, tint.b);
        SDL_SetTextureAlphaMod(rec.tex, tint.a);
        // SDL 2.28: RenderCopyExF takes an integer source rect and a float
        // destination rect.
        SDL_Rect src{static_cast<int>(source.x), static_cast<int>(source.y),
                     static_cast<int>(source.width), static_cast<int>(source.height)};
        SDL_FRect dst{dest.x, dest.y, dest.width, dest.height};
        // raylib flips the source rect vertically when height is negative;
        // the runtime never does this, but keep the semantics cheaply.
        SDL_RendererFlip flip = SDL_FLIP_NONE;
        if (src.h < 0)
        {
            src.y += src.h;
            src.h = -src.h;
            flip = static_cast<SDL_RendererFlip>(flip | SDL_FLIP_VERTICAL);
        }
        SDL_RenderCopyExF(g_renderer, rec.tex, &src, &dst, rotation, nullptr, flip);
    }

    void TakeScreenshot(const char *fileName)
    {
        if (!g_renderer || !fileName)
            return;
        SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormat(0, g_screenW, g_screenH, 32, SDL_PIXELFORMAT_RGBA32);
        if (!surf)
            return;
        if (SDL_RenderReadPixels(g_renderer, nullptr, SDL_PIXELFORMAT_RGBA32, surf->pixels, surf->pitch) == 0)
            SDL_SaveBMP(surf, fileName);
        SDL_FreeSurface(surf);
    }

    void ShowCursor(void) { SDL_ShowCursor(SDL_ENABLE); }
    void HideCursor(void) { SDL_ShowCursor(SDL_DISABLE); }
    void SetClipboardText(const char *) {}
    const char *GetClipboardText(void) { return ""; }
    const char *GetApplicationDirectory(void) { return "/switch/atv2/"; }

    // ------------------------------------------------------------------
    // Input
    // ------------------------------------------------------------------
    bool IsKeyDown(int) { return false; }
    bool IsKeyPressed(int) { return false; }

    bool IsGamepadAvailable(int gamepad)
    {
        if (gamepad != 0)
            return false;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        return g_input.controllerPresent;
    }

    bool IsGamepadButtonDown(int gamepad, int button)
    {
        if (gamepad != 0 || button < 0 || button >= 32)
            return false;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        return g_input.buttons[button];
    }

    bool IsGamepadButtonPressed(int gamepad, int button)
    {
        if (gamepad != 0 || button < 0 || button >= 32)
            return false;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        return g_input.buttons[button] && !g_input.buttonsPrev[button];
    }

    float GetGamepadAxisMovement(int gamepad, int axis)
    {
        if (gamepad != 0 || axis < 0 || axis >= 8)
            return 0.0f;
        std::lock_guard<std::mutex> lock(g_inputMutex);
        return g_input.axes[axis];
    }

    void PollInputEvents(void) {} // events are pumped in BeginDrawing

    // ------------------------------------------------------------------
    // Textures / images
    // ------------------------------------------------------------------
    Texture2D LoadTextureFromImage(Image image)
    {
        Texture2D result{};
        {
            char buf[128];
            std::snprintf(buf, sizeof(buf), "tex: create begin %dx%d fmt=%d data=%s",
                          image.width, image.height, static_cast<int>(image.format),
                          image.data ? "set" : "null");
            atv2HostLog(buf);
        }
        if (g_dekoMode)
        {
            if (!g_dekoReady || !image.data || image.width <= 0 || image.height <= 0)
                return result;
            TextureRecord rec;
            rec.width = image.width;
            rec.height = image.height;
            if (!dekoCreateTextureImage(rec, image.width, image.height))
            {
                dekoLogFail("texture image create");
                return result;
            }
            atv2Stage("tex: deko create done");
            if (unsigned char *rgba = toRgba(image))
            {
                const uint32_t rowBytes = static_cast<uint32_t>(image.width) * 4u;
                for (int y = 0; y < image.height; ++y)
                    std::memcpy(rec.dkCpuAddr + static_cast<size_t>(y) * rec.dkStride,
                                rgba + static_cast<size_t>(y) * rowBytes, rowBytes);
                dkMemBlockFlushCpuCache(rec.dkBlock, 0, rec.dkStride * static_cast<uint32_t>(image.height));
                std::free(rgba);
            }
            g_textures.push_back(rec);
            result.id = static_cast<unsigned int>(g_textures.size());
            result.width = image.width;
            result.height = image.height;
            result.mipmaps = 1;
            result.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
            return result;
        }
        if (!g_renderer || !image.data || image.width <= 0 || image.height <= 0)
            return result;
        unsigned char *rgba = toRgba(image);
        if (!rgba)
            return result;
        SDL_Texture *tex = SDL_CreateTexture(g_renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STREAMING, image.width, image.height);
        if (!tex)
        {
            std::free(rgba);
            return result;
        }
        SDL_UpdateTexture(tex, nullptr, rgba, image.width * 4);
        atv2Stage("tex: create done (sdl)");
        std::free(rgba);
        TextureRecord rec;
        rec.tex = tex;
        rec.width = image.width;
        rec.height = image.height;
        g_textures.push_back(rec);
        result.id = static_cast<unsigned int>(g_textures.size());
        result.width = image.width;
        result.height = image.height;
        result.mipmaps = 1;
        result.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        return result;
    }

    void UpdateTexture(Texture2D texture, const void *pixels)
    {
        if (texture.id == 0 || texture.id > g_textures.size() || !pixels)
            return;
        TextureRecord &rec = g_textures[texture.id - 1];
        if (g_dekoMode)
        {
            if (!rec.dkCpuAddr)
                return;
            static bool s_firstUpload = true;
            if (s_firstUpload)
            {
                s_firstUpload = false;
                atv2Stage("deko: first upload");
            }
            const uint8_t *src = static_cast<const uint8_t *>(pixels);
            const uint32_t rowBytes = static_cast<uint32_t>(rec.width) * 4u;
            for (int y = 0; y < rec.height; ++y)
                std::memcpy(rec.dkCpuAddr + static_cast<size_t>(y) * rec.dkStride,
                            src + static_cast<size_t>(y) * rowBytes, rowBytes);
            dkMemBlockFlushCpuCache(rec.dkBlock, 0, rec.dkStride * static_cast<uint32_t>(rec.height));
            return;
        }
        if (rec.tex)
            SDL_UpdateTexture(rec.tex, nullptr, pixels, rec.width * 4);
    }

    void UnloadTexture(Texture2D texture)
    {
        if (texture.id == 0 || texture.id > g_textures.size())
            return;
        TextureRecord &rec = g_textures[texture.id - 1];
        if (g_dekoMode)
        {
            dekoDestroyTextureImage(rec);
            return;
        }
        if (rec.tex)
            SDL_DestroyTexture(rec.tex);
        rec.tex = nullptr;
    }

    void SetTextureFilter(Texture2D texture, int filter)
    {
        if (texture.id == 0 || texture.id > g_textures.size())
            return;
        TextureRecord &rec = g_textures[texture.id - 1];
        if (g_dekoMode)
        {
            rec.dkLinear = filter != TEXTURE_FILTER_POINT;
            return;
        }
        if (rec.tex)
            SDL_SetTextureScaleMode(rec.tex, filter == TEXTURE_FILTER_POINT ? SDL_ScaleModeNearest : SDL_ScaleModeLinear);
    }

    Image GenImageColor(int width, int height, Color color)
    {
        Image img{};
        img.width = width;
        img.height = height;
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        img.data = std::malloc(static_cast<size_t>(width) * height * 4u);
        if (img.data)
        {
            unsigned char *p = static_cast<unsigned char *>(img.data);
            for (int i = 0; i < width * height; ++i)
            {
                p[i * 4] = color.r; p[i * 4 + 1] = color.g; p[i * 4 + 2] = color.b; p[i * 4 + 3] = color.a;
            }
        }
        return img;
    }

    Image LoadImage(const char *fileName)
    {
        Image img{};
        if (!fileName)
            return img;
        // BMP only (SDL_LoadBMP). Other formats fail soft: callers in the
        // texture-replacement path guard on null data.
        SDL_Surface *surf = SDL_LoadBMP(fileName);
        if (!surf)
            return img;
        SDL_Surface *rgba = SDL_ConvertSurfaceFormat(surf, SDL_PIXELFORMAT_RGBA32, 0);
        SDL_FreeSurface(surf);
        if (!rgba)
            return img;
        img.width = rgba->w;
        img.height = rgba->h;
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        img.data = std::malloc(static_cast<size_t>(rgba->w) * rgba->h * 4u);
        if (img.data)
        {
            if (rgba->pitch == rgba->w * 4)
            {
                std::memcpy(img.data, rgba->pixels, static_cast<size_t>(rgba->w) * rgba->h * 4u);
            }
            else
            {
                for (int y = 0; y < rgba->h; ++y)
                    std::memcpy(static_cast<unsigned char *>(img.data) + static_cast<size_t>(y) * rgba->w * 4u,
                                static_cast<unsigned char *>(rgba->pixels) + static_cast<size_t>(y) * rgba->pitch,
                                static_cast<size_t>(rgba->w) * 4u);
            }
        }
        SDL_FreeSurface(rgba);
        return img;
    }

    void UnloadImage(Image image)
    {
        std::free(image.data);
    }

    void ImageFormat(Image *image, int newFormat)
    {
        if (!image || !image->data || image->format == newFormat)
            return;
        if (newFormat != PIXELFORMAT_UNCOMPRESSED_R8G8B8A8)
        {
            // Only conversion TO RGBA8 is implemented (the only direction
            // the runtime requests); anything else is left unchanged.
            return;
        }
        unsigned char *rgba = toRgba(*image);
        if (!rgba)
            return;
        std::free(image->data);
        image->data = rgba;
        image->format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    }

    bool ExportImage(Image image, const char *fileName)
    {
        if (!image.data || !fileName)
            return false;
        unsigned char *rgba = toRgba(image);
        if (!rgba)
            return false;
        SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom(rgba, image.width, image.height, 32,
                                                               image.width * 4, SDL_PIXELFORMAT_RGBA32);
        bool ok = false;
        if (surf)
        {
            ok = SDL_SaveBMP(surf, fileName) == 0;
            SDL_FreeSurface(surf);
        }
        std::free(rgba);
        return ok;
    }

    // ------------------------------------------------------------------
    // Compression: raw DEFLATE (zlib, -MAX_WBITS), per the Suzuki contract
    // ------------------------------------------------------------------
    unsigned char *CompressData(const unsigned char *data, int dataSize, int *compDataSize)
    {
        if (compDataSize)
            *compDataSize = 0;
        if (!data || dataSize <= 0)
            return nullptr;
        z_stream zs{};
        if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) != Z_OK)
            return nullptr;
        const uLong bound = deflateBound(&zs, static_cast<uLong>(dataSize));
        unsigned char *out = static_cast<unsigned char *>(std::malloc(bound));
        if (!out)
        {
            deflateEnd(&zs);
            return nullptr;
        }
        zs.next_in = const_cast<Bytef *>(data);
        zs.avail_in = static_cast<uInt>(dataSize);
        zs.next_out = out;
        zs.avail_out = static_cast<uInt>(bound);
        const int rc = deflate(&zs, Z_FINISH);
        const uLong produced = zs.total_out;
        deflateEnd(&zs);
        if (rc != Z_STREAM_END)
        {
            std::free(out);
            return nullptr;
        }
        if (compDataSize)
            *compDataSize = static_cast<int>(produced);
        return out;
    }

    unsigned char *DecompressData(const unsigned char *compData, int compDataSize, int *dataSize)
    {
        if (dataSize)
            *dataSize = 0;
        if (!compData || compDataSize <= 0)
            return nullptr;
        z_stream zs{};
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK)
            return nullptr;
        size_t capacity = static_cast<size_t>(compDataSize) * 4u + 4096u;
        unsigned char *out = static_cast<unsigned char *>(std::malloc(capacity));
        if (!out)
        {
            inflateEnd(&zs);
            return nullptr;
        }
        zs.next_in = const_cast<Bytef *>(compData);
        zs.avail_in = static_cast<uInt>(compDataSize);
        int rc = Z_OK;
        while (rc == Z_OK)
        {
            if (zs.total_out >= capacity)
            {
                const size_t newCap = capacity * 2u;
                unsigned char *grown = static_cast<unsigned char *>(std::realloc(out, newCap));
                if (!grown)
                {
                    std::free(out);
                    inflateEnd(&zs);
                    return nullptr;
                }
                out = grown;
                capacity = newCap;
            }
            zs.next_out = out + zs.total_out;
            zs.avail_out = static_cast<uInt>(capacity - zs.total_out);
            rc = inflate(&zs, Z_NO_FLUSH);
        }
        const uLong produced = zs.total_out;
        inflateEnd(&zs);
        if (rc != Z_STREAM_END)
        {
            std::free(out);
            return nullptr;
        }
        if (dataSize)
            *dataSize = static_cast<int>(produced);
        return out;
    }

    // ------------------------------------------------------------------
    // Memory
    // ------------------------------------------------------------------
    void *MemAlloc(unsigned int size) { return std::malloc(size); }
    void MemFree(void *ptr) { std::free(ptr); }

    // ------------------------------------------------------------------
    // Audio
    // ------------------------------------------------------------------
    void InitAudioDevice(void)
    {
        if (g_atv2DiagConfig.audio == 0)
        {
            std::fprintf(stderr, "[host] audio off by atv2.ini\n");
            atv2HostLog("[host] audio off by atv2.ini");
            return;
        }
        atv2Stage("raylib: audio open begin");
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
        {
            std::fprintf(stderr, "[host] SDL audio init failed: %s\n", SDL_GetError());
            return;
        }
        SDL_AudioSpec want{};
        want.freq = kAudioFreq;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 1024;
        want.callback = audioCallback;
        want.userdata = nullptr;
        SDL_AudioSpec have{};
        g_audioDevice = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (g_audioDevice == 0)
        {
            std::fprintf(stderr, "[host] SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
            return;
        }
        if (have.freq != kAudioFreq || have.format != AUDIO_S16SYS || have.channels != 2)
        {
            std::fprintf(stderr, "[host] audio device format mismatch (freq=%d fmt=0x%x ch=%d); closing\n",
                         have.freq, have.format, have.channels);
            SDL_CloseAudioDevice(g_audioDevice);
            g_audioDevice = 0;
            return;
        }
        g_audioReady = true;
        SDL_PauseAudioDevice(g_audioDevice, 0);
        std::fprintf(stderr, "[host] audio device up: %d Hz S16 stereo\n", have.freq);
        atv2HostLog("[host] audio device up");
        atv2Stage("raylib: audio open done");
    }

    void CloseAudioDevice(void)
    {
        if (g_audioDevice)
        {
            SDL_PauseAudioDevice(g_audioDevice, 1);
            SDL_CloseAudioDevice(g_audioDevice);
            g_audioDevice = 0;
        }
        g_audioReady = false;
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }

    bool IsAudioDeviceReady(void) { return g_audioReady; }
    void SetAudioStreamBufferSizeDefault(int) {}

    Wave LoadWaveFromMemory(const char *fileType, const unsigned char *fileData, int dataSize)
    {
        Wave wave{};
        if (!fileData || dataSize <= 0 || !fileType || std::strcmp(fileType, ".wav") != 0)
            return wave;
        SDL_RWops *rw = SDL_RWFromConstMem(fileData, dataSize);
        if (!rw)
            return wave;
        SDL_AudioSpec spec{};
        Uint8 *pcm = nullptr;
        Uint32 pcmLen = 0;
        if (!SDL_LoadWAV_RW(rw, 1, &spec, &pcm, &pcmLen))
            return wave;
        // Convert to device format (48 kHz S16 stereo) with SDL's converter.
        SDL_AudioCVT cvt{};
        if (SDL_BuildAudioCVT(&cvt, spec.format, spec.channels, spec.freq, AUDIO_S16SYS, 2, kAudioFreq) < 0)
        {
            SDL_FreeWAV(pcm);
            return wave;
        }
        std::vector<uint8_t> buf(static_cast<size_t>(pcmLen) * static_cast<size_t>(std::max(1, cvt.len_mult)));
        std::memcpy(buf.data(), pcm, pcmLen);
        cvt.buf = buf.data();
        cvt.len = static_cast<int>(pcmLen);
        SDL_FreeWAV(pcm);
        if (SDL_ConvertAudio(&cvt) != 0)
            return wave;
        wave.frameCount = static_cast<unsigned int>(cvt.len_cvt / 4);
        wave.sampleRate = kAudioFreq;
        wave.sampleSize = 16;
        wave.channels = 2;
        wave.data = std::malloc(cvt.len_cvt > 0 ? cvt.len_cvt : 4);
        if (wave.data)
            std::memcpy(wave.data, cvt.buf, cvt.len_cvt);
        return wave;
    }

    void UnloadWave(Wave wave)
    {
        std::free(wave.data);
    }

    Sound LoadSoundFromWave(Wave wave)
    {
        Sound sound{};
        if (!wave.data || wave.frameCount == 0)
            return sound;
        SoundState *state = new SoundState();
        const int16_t *src = static_cast<const int16_t *>(wave.data);
        if (wave.channels == 2 && wave.sampleSize == 16)
        {
            state->pcm.assign(src, src + wave.frameCount * 2u);
        }
        else if (wave.channels == 1 && wave.sampleSize == 16)
        {
            state->pcm.resize(static_cast<size_t>(wave.frameCount) * 2u);
            for (unsigned int i = 0; i < wave.frameCount; ++i)
            {
                state->pcm[i * 2u] = src[i];
                state->pcm[i * 2u + 1] = src[i];
            }
        }
        else
        {
            delete state;
            return sound;
        }
        state->frameCount = wave.frameCount;
        sound.stream.buffer = reinterpret_cast<AudioBuffer *>(state);
        sound.stream.sampleRate = kAudioFreq;
        sound.stream.sampleSize = 16;
        sound.stream.channels = 2;
        sound.frameCount = wave.frameCount;
        {
            std::lock_guard<std::mutex> lock(g_audioMutex);
            g_liveSounds.push_back(state);
        }
        return sound;
    }

    void PlaySound(Sound sound)
    {
        SoundState *s = soundState(sound);
        if (!s)
            return;
        std::lock_guard<std::mutex> lock(g_audioMutex);
        s->cursor = 0.0;
        s->playing = true;
    }

    void StopSound(Sound sound)
    {
        SoundState *s = soundState(sound);
        if (!s)
            return;
        std::lock_guard<std::mutex> lock(g_audioMutex);
        s->playing = false;
    }

    void UnloadSound(Sound sound)
    {
        SoundState *s = soundState(sound);
        if (!s)
            return;
        {
            std::lock_guard<std::mutex> lock(g_audioMutex);
            s->playing = false;
            auto it = std::find(g_liveSounds.begin(), g_liveSounds.end(), s);
            if (it != g_liveSounds.end())
                g_liveSounds.erase(it);
        }
        delete s;
    }

    bool IsSoundPlaying(Sound sound)
    {
        SoundState *s = soundState(sound);
        if (!s)
            return false;
        std::lock_guard<std::mutex> lock(g_audioMutex);
        return s->playing;
    }

    void SetSoundPitch(Sound sound, float pitch)
    {
        SoundState *s = soundState(sound);
        if (s && pitch > 0.0f)
            s->pitch = pitch;
    }

    void SetSoundVolume(Sound sound, float volume)
    {
        SoundState *s = soundState(sound);
        if (s)
            s->volume = volume < 0.0f ? 0.0f : volume;
    }

    AudioStream LoadAudioStream(unsigned int sampleRate, unsigned int sampleSize, unsigned int channels)
    {
        AudioStream stream{};
        StreamState *state = new StreamState();
        state->sampleRate = sampleRate;
        state->channels = channels;
        (void)sampleSize;
        stream.buffer = reinterpret_cast<AudioBuffer *>(state);
        stream.sampleRate = sampleRate;
        stream.sampleSize = sampleSize;
        stream.channels = channels;
        std::lock_guard<std::mutex> lock(g_audioMutex);
        g_streamState = state;
        return stream;
    }

    bool IsAudioStreamValid(AudioStream stream)
    {
        return stream.buffer != nullptr;
    }

    void SetAudioStreamCallback(AudioStream stream, AudioCallback callback)
    {
        if (stream.buffer)
            reinterpret_cast<StreamState *>(stream.buffer)->callback = callback;
    }

    void PlayAudioStream(AudioStream stream)
    {
        if (stream.buffer)
            reinterpret_cast<StreamState *>(stream.buffer)->playing = true;
    }

    void StopAudioStream(AudioStream stream)
    {
        if (stream.buffer)
            reinterpret_cast<StreamState *>(stream.buffer)->playing = false;
    }

    void UnloadAudioStream(AudioStream stream)
    {
        if (!stream.buffer)
            return;
        StreamState *state = reinterpret_cast<StreamState *>(stream.buffer);
        {
            std::lock_guard<std::mutex> lock(g_audioMutex);
            if (g_streamState == state)
                g_streamState = nullptr;
        }
        delete state;
    }
} // extern "C"
