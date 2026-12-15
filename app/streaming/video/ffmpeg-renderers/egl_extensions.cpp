#include "renderer.h"

static QStringList egl_get_extensions(EGLDisplay dpy) {
    const auto EGLExtensionsStr = eglQueryString(dpy, EGL_EXTENSIONS);
    if (!EGLExtensionsStr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "Unable to get EGL extensions: %d", eglGetError());
        return QStringList();
    }
    return QString(EGLExtensionsStr).split(" ");
}

EGLExtensions::EGLExtensions(EGLDisplay dpy) :
    m_Extensions(egl_get_extensions(dpy)),
    m_MajorVersion(0),
    m_MinorVersion(0)
{
    const char* eglVersion = eglQueryString(dpy, EGL_VERSION);
    int eglMajor = 0, eglMinor = 0;
    if (eglVersion != nullptr && SDL_sscanf(eglVersion, "%d.%d", &eglMajor, &eglMinor) == 2) {
        m_MajorVersion = eglMajor;
        m_MinorVersion = eglMinor;
    }
    SDL_assert(m_MajorVersion > 0);
}

bool EGLExtensions::isSupported(const QString &extension) const {
    return m_Extensions.contains(extension);
}

bool EGLExtensions::versionAtLeast(int major, int minor) const {
    if (major < m_MajorVersion) {
        return true;
    }
    else if (major == m_MajorVersion && minor <= m_MinorVersion) {
        return true;
    }
    else {
        return false;
    }
}

int EGLExtensions::getMajorVersion() const {
    return m_MajorVersion;
}

int EGLExtensions::getMinorVersion() const {
    return m_MinorVersion;
}
