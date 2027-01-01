/* A cover for the remote, as Spotify made it: the bytes are not changed, not scaled and not compressed again. */
#ifndef SPOTIFY_PICTURE_H
#define SPOTIFY_PICTURE_H

/* Copies the picture to "to" and returns its length. 0: it is not a JPEG, or it is longer than sz bytes. The size comes from the
 * picture's own header. */
static size_t picture_original(const unsigned char *in, size_t len, unsigned char *to, size_t sz, int *w, int *h) {
    if (len < 4 || len > sz || in[0] != 0xFF || in[1] != 0xD8) return 0;
    for (size_t at = 2; at + 9 < len && in[at] == 0xFF; at += 2 + ((size_t)in[at + 2] << 8 | in[at + 3])) {
        if (in[at + 1] < 0xC0 || in[at + 1] > 0xC2) continue; /* the part that has the size */
        *h = in[at + 5] << 8 | in[at + 6];
        *w = in[at + 7] << 8 | in[at + 8];
        memcpy(to, in, len);
        return len;
    }
    return 0;
}
#endif
