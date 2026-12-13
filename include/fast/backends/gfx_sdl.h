#pragma once

#include <memory>
#include "gfx_window_manager_api.h"

namespace Ship {
class ConsoleVariable;
class Config;
class FileDrop;
} // namespace Ship

namespace Fast {
class Fast3dGui;

/**
 * @brief SDL implementation of the Fast3D window/input backend.
 *
 * Handles window creation, input polling, fullscreen transitions, framerate
 * pacing, and callback forwarding to the renderer/runtime.
 */
class GfxWindowBackendSDL final : public GfxWindowBackend {
  public:
    /** @brief Constructs the backend with optional shared engine dependencies. */
    GfxWindowBackendSDL(std::shared_ptr<Ship::Config> config = nullptr,
                        std::shared_ptr<Ship::FileDrop> fileDrop = nullptr,
                        std::shared_ptr<Ship::ConsoleVariable> consoleVariable = nullptr,
                        std::shared_ptr<Fast::Fast3dGui> fast3dGui = nullptr);
    ~GfxWindowBackendSDL() override;

    /** @name GfxWindowBackend implementation */
    /** @{ */
    void Init(const char* gameName, const char* apiName, bool startFullScreen, uint32_t width, uint32_t height,
              int32_t posX, int32_t posY) override;
    void Close() override;
    void SetKeyboardCallbacks(bool (*onKeyDown)(int scancode), bool (*onKeyUp)(int scancode),
                              void (*onAllKeysUp)()) override;
    void SetMouseCallbacks(bool (*onMouseButtonDown)(int btn), bool (*onMouseButtonUp)(int btn)) override;
    void SetFullscreenChangedCallback(void (*onFullscreenChanged)(bool is_now_fullscreen)) override;
    void SetFullscreen(bool fullscreen) override;
    void GetActiveWindowRefreshRate(uint32_t* refreshRate) override;
    void SetCursorVisibility(bool visability) override;
    void SetMousePos(int32_t posX, int32_t posY) override;
    void GetMousePos(int32_t* x, int32_t* y) override;
    void GetMouseDelta(int32_t* x, int32_t* y) override;
    void GetMouseWheel(float* x, float* y) override;
    bool GetMouseState(uint32_t btn) override;
    void SetMouseCapture(bool capture) override;
    bool IsMouseCaptured() override;
    void GetDimensions(uint32_t* width, uint32_t* height, int32_t* posX, int32_t* posY) override;
    void SetDimensions(uint32_t width, uint32_t height, int32_t posX, int32_t posY) override;
    Ship::WindowRect GetPrimaryMonitorRect() override;
    void HandleEvents() override;
    bool IsFrameReady() override;
    void SwapBuffersBegin() override;
    void SwapBuffersEnd() override;
    double GetTime() override;
    int GetTargetFps();
    void SetTargetFps(int fps) override;
    void SetMaxFrameLatency(int latency) override;
    const char* GetKeyName(int scancode) override;
    bool CanDisableVsync() override;
    bool IsRunning() override;
    void Destroy() override;
    bool IsFullscreen() override;
    /** @} */
  private:
    void SetFullscreenImpl(bool on, bool call_callback);
    void HandleSingleEvent(SDL_Event& event);
    int TranslateScancode(int scancode) const;
    int UntranslateScancode(int translatedScancode) const;
    void OnKeydown(int scancode) const;
    void OnKeyup(int scancode) const;
    void OnMouseButtonDown(int btn) const;
    void OnMouseButtonUp(int btn) const;
    void SyncFramerateWithTime() const;

#ifdef __SWITCH__
    bool mUseDeko3d = false;
#endif
    SDL_Window* mWnd = nullptr;
    SDL_Rect mCursorClip{};
    SDL_GLContext mCtx = nullptr;
    SDL_Renderer* mRenderer = nullptr;
    int mSdlToLusTable[512];
    float mMouseWheelX = 0.0f;
    float mMouseWheelY = 0.0f;
#ifdef __OpenBSD__
    int mBsdTick; // store kern.clockrate's tick (microseconds) to adjust sleep timing
#endif
    // OTRTODO: These are redundant. Info can be queried from SDL.
    int mWindowWidth = 640;
    int mWindowHeight = 480;
    void (*mOnAllKeysUp)();

    std::shared_ptr<Ship::ConsoleVariable> mConsoleVariable;
    std::shared_ptr<Ship::Config> mConfig;
    std::shared_ptr<Ship::FileDrop> mFileDrop;
    std::shared_ptr<Fast::Fast3dGui> mFast3dGui;
};
} // namespace Fast
