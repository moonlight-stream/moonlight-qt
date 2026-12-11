#pragma once

#include <QByteArray>

#include <string.h>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/objects.h>
#include <openssl/opensslv.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>

#if (OPENSSL_VERSION_NUMBER < 0x10100000L)
#define OpenSSL_version_num() SSLeay()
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
#define EVP_MD_get_size(md) EVP_MD_size((md))
#define EVP_PKEY_get_bits(pkey) EVP_PKEY_bits((pkey))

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

    inline const EVP_MD* getDigestForKey(EVP_PKEY* pkey) {
        const EVP_MD* md = nullptr;
        int ret = 0;

#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
        char defaultMdName[64] = {};
        ret = EVP_PKEY_get_default_digest_name(pkey, defaultMdName, sizeof(defaultMdName));
        if (ret == 2 && strcmp(defaultMdName, "UNDEF") == 0) {
            return nullptr;
        }
        if (ret > 0) {
            md = EVP_get_digestbyname(defaultMdName);
        }
#else
        int mdNid = NID_undef;
        ret = EVP_PKEY_get_default_digest_nid(pkey, &mdNid);
        if (ret == 2 && mdNid == NID_undef) {
            return nullptr;
        }
        if (ret > 0 && mdNid != NID_undef) {
            md = EVP_get_digestbynid(mdNid);
        }
#endif

        // Honor mandatory default digests
        if (ret == 2 && md != nullptr) {
            return md;
        }

        // Match ECDSA digest strength to curve size (OpenSSL defaults all EC curves to SHA-256)
#if (OPENSSL_VERSION_NUMBER >= 0x30000000L)
        if (EVP_PKEY_is_a(pkey, "EC")) {
#else
        if (EVP_PKEY_base_id(pkey) == EVP_PKEY_EC) {
#endif
            int bits = EVP_PKEY_get_bits(pkey);
            if (bits > 384) {
                return EVP_sha512();
            }
            else if (bits > 256) {
                return EVP_sha384();
            }
            else {
                return EVP_sha256();
            }
        }

        // Enforce >= 256-bit digest (OpenSSL 1.0.x defaults RSA to SHA-1)
        if (md != nullptr && EVP_MD_get_size(md) >= 32) {
            return md;
        }
        else {
            // Default to SHA-256
            return EVP_sha256();
        }
    }
}
