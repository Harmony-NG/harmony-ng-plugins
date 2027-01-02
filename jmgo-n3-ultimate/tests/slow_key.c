/* Delay the real RSA key generation only in the host test daemon.
 * Linker wrapping keeps production code and its timeouts unchanged. */
#define _DEFAULT_SOURCE
#include <unistd.h>
#include "bearssl.h"

uint32_t __real_br_rsa_i31_keygen(const br_prng_class **rng, br_rsa_private_key *sk,
    void *priv, br_rsa_public_key *pk, void *pub, unsigned size, uint32_t exp);
uint32_t __wrap_br_rsa_i31_keygen(const br_prng_class **rng, br_rsa_private_key *sk,
    void *priv, br_rsa_public_key *pk, void *pub, unsigned size, uint32_t exp) {
    sleep(4);
    return __real_br_rsa_i31_keygen(rng,sk,priv,pk,pub,size,exp);
}
