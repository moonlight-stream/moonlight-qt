#pragma once

#include <QByteArray>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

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

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
#define EVP_MD_CTX_new() EVP_MD_CTX_create()
#define EVP_MD_CTX_free(ctx) EVP_MD_CTX_destroy((ctx))
#define X509_getm_notBefore(x) X509_get_notBefore((x))
#define X509_getm_notAfter(x) X509_get_notAfter((x))
#define ASN1_STRING_get0_data(x) ASN1_STRING_data(const_cast<ASN1_STRING*>(static_cast<const ASN1_STRING*>(x)))

inline void X509_get0_signature(const ASN1_BIT_STRING** psig, const X509_ALGOR** palg, const X509* x) {
    if (psig != nullptr) {
        *psig = x->signature;
    }
    if (palg != nullptr) {
        *palg = x->sig_alg;
    }
}
#endif

#if (OPENSSL_VERSION_NUMBER < 0x10101000L)
#define EVP_DigestVerify(ctx, sigret, siglen, tbs, tbslen) \
    (EVP_DigestVerifyUpdate((ctx), (tbs), (tbslen)) > 0 ? \
     EVP_DigestVerifyFinal((ctx), const_cast<unsigned char*>(static_cast<const unsigned char*>(sigret)), (siglen)) : -1)
#define EVP_DigestSign(ctx, sigret, siglen, tbs, tbslen) \
    (((sigret) == nullptr || EVP_DigestSignUpdate((ctx), (tbs), (tbslen)) > 0) ? \
     EVP_DigestSignFinal((ctx), (sigret), (siglen)) : 0)
#endif

#if (OPENSSL_VERSION_NUMBER < 0x30000000L)
inline EVP_PKEY* EVP_RSA_gen(int bits) {
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr);
    if (ctx == nullptr) {
        return nullptr;
    }

    EVP_PKEY* pk = nullptr;
    if (EVP_PKEY_keygen_init(ctx) > 0 &&
        EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, bits) > 0) {
        EVP_PKEY_keygen(ctx, &pk);
    }

    EVP_PKEY_CTX_free(ctx);
    return pk;
}
#endif

#if (OPENSSL_VERSION_NUMBER < 0x40100000L)
#define ASN1_STRING_get_length(x) ASN1_STRING_length((x))
#endif
