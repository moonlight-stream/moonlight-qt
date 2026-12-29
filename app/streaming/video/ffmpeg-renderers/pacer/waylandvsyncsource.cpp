#include "waylandvsyncsource.h"

#include <SDL_syswm.h>

#ifndef SDL_VIDEO_DRIVER_WAYLAND
#warning Unable to use WaylandVsyncSource without SDL support
#else

const struct wl_callback_listener WaylandVsyncSource::s_FrameListener = {
    .done = WaylandVsyncSource::frameDone,
};

WaylandVsyncSource::WaylandVsyncSource(Pacer* pacer)
    : m_Pacer(pacer),
      m_Display(nullptr),
      m_Surface(nullptr),
      m_Callback(nullptr),
      m_SurfaceLock(0)
{
    SDL_AtomicSet(&m_CommitPending, 0);
}

WaylandVsyncSource::~WaylandVsyncSource()
{
    if (m_Callback != nullptr) {
        wl_callback_destroy(m_Callback);
        wl_display_roundtrip(m_Display);
    }
}

bool WaylandVsyncSource::initialize(SDL_Window* window, int)
{
    SDL_SysWMinfo info;

    SDL_VERSION(&info.version);

    if (!SDL_GetWindowWMInfo(window, &info)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_GetWindowWMInfo() failed: %s",
                     SDL_GetError());
        return false;
    }

    // Pacer should not create us for non-Wayland windows
    SDL_assert(info.subsystem == SDL_SYSWM_WAYLAND);

    m_Display = info.info.wl.display;
    m_Surface = info.info.wl.surface;

    // Enqueue our first frame callback
    m_Callback = wl_surface_frame(m_Surface);
    wl_callback_add_listener(m_Callback, &s_FrameListener, this);
    wl_surface_commit(m_Surface);
    wl_display_flush(m_Display);

    return true;
}

void WaylandVsyncSource::beginRender()
{
    // Hold off our commits until the renderer has presented this frame
    SDL_AtomicLock(&m_SurfaceLock);
}

void WaylandVsyncSource::endRender()
{
    SDL_AtomicUnlock(&m_SurfaceLock);

    // Perform the commit that frameDone() deferred while we were rendering
    commitSurface();
}

// Called on the main thread by frameDone() and on the render thread by endRender()
void WaylandVsyncSource::commitSurface()
{
    // EGL and Vulkan WSI present a frame by sending several requests for
    // our surface followed by a commit. If our commit arrives in the middle
    // of those, the compositor applies an incomplete frame. With explicit
    // sync, that is a fatal protocol error because the acquire and release
    // points are set before the buffer is attached.
    //
    // NB: We must not block the main thread here. If the surface is busy,
    // the commit stays pending for the lock holder to perform after unlocking.
    while (SDL_AtomicGet(&m_CommitPending) && SDL_AtomicTryLock(&m_SurfaceLock)) {
        if (SDL_AtomicSet(&m_CommitPending, 0)) {
            wl_surface_commit(m_Surface);
            wl_display_flush(m_Display);
        }
        SDL_AtomicUnlock(&m_SurfaceLock);
    }
}

bool WaylandVsyncSource::isAsync()
{
    // Wayland frame callbacks are asynchronous
    return true;
}

void WaylandVsyncSource::frameDone(void* data, struct wl_callback* oldCb, uint32_t)
{
    auto me = (WaylandVsyncSource*)data;

    // Free this callback
    SDL_assert(oldCb == me->m_Callback);
    wl_callback_destroy(oldCb);

    // Wake the Pacer Vsync thread
    me->m_Pacer->signalVsync();

    // Register for another callback
    me->m_Callback = wl_surface_frame(me->m_Surface);
    wl_callback_add_listener(me->m_Callback, &s_FrameListener, data);

    // The request takes effect on the next commit. Commit now unless the
    // renderer is presenting, in which case endRender() will do it.
    SDL_AtomicSet(&me->m_CommitPending, 1);
    me->commitSurface();
}

#endif
