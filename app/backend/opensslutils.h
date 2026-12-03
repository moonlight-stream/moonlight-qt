#pragma once

#include <QByteArray>

#include <openssl/bio.h>
#include <openssl/opensslv.h>

namespace OpenSSLUtils {
    inline BIO* createBioFromByteArray(const QByteArray& data) {
#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
        return BIO_new_mem_buf(const_cast<char*>(data.constData()), static_cast<int>(data.size()));
#else
        return BIO_new_mem_buf(data.constData(), static_cast<int>(data.size()));
#endif
    }

    // Prevent passing temporaries since BIO_new_mem_buf borrows data.constData()
    BIO* createBioFromByteArray(const QByteArray&&) = delete;
}
