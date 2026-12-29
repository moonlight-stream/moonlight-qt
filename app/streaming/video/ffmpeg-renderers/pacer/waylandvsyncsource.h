#pragma once

#include "pacer.h"

#include <wayland-client-core.h>
#include <wayland-client-protocol.h>

class WaylandVsyncSource : public IVsyncSource
{
public:
    WaylandVsyncSource(Pacer* pacer);

    virtual ~WaylandVsyncSource();

    virtual bool initialize(SDL_Window* window, int displayFps) override;

    virtual bool isAsync() override;

    virtual void beginRender() override;

    virtual void endRender() override;

private:
    void commitSurface();

    static void frameDone(void* data, struct wl_callback* oldCb, uint32_t time);

    static const struct wl_callback_listener s_FrameListener;

    Pacer* m_Pacer;
    wl_display* m_Display;
    wl_surface* m_Surface;
    wl_callback* m_Callback;
    SDL_SpinLock m_SurfaceLock;
    SDL_atomic_t m_CommitPending;
};

