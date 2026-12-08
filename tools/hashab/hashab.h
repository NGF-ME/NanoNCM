#ifndef HASHAB_H
#define HASHAB_H
#include <stdint.h>
#define HASHAB_SIZE 57
#define HASHAB_RANDOM_SIZE 23
/* uuid = the iPod's 8-byte FireWire GUID (USB serial number). */
void hashab_compute(const uint8_t sha1[20], const uint8_t uuid[8], const uint8_t rnd[HASHAB_RANDOM_SIZE], uint8_t out[HASHAB_SIZE]);
void hashab_extract_random(const uint8_t sig[HASHAB_SIZE], uint8_t rnd[HASHAB_RANDOM_SIZE]);
int  hashab_verify(const uint8_t sig[HASHAB_SIZE], const uint8_t sha1[20], const uint8_t uuid[8]);
#endif
