/*
 * cert_init.c - shared client credential state used by libgamestream and the
 * managed WMP host's per-step HTTP/pairing API.
 */
#include <openssl/x509.h>
#include <openssl/evp.h>

X509 *g_Cert;
EVP_PKEY *g_PrivateKey;
char *g_UniqueId;
char *g_CertHex;
