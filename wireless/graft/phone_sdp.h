/* Blue SDK hands the callback AttributeListsByteCount, AttributeLists and
 * ContinuationState. Request only attribute 0x0004 and reject partial pages. */
static unsigned sdp_sequence(const unsigned char **p, unsigned *left)
{
    if (*left < 2) return 0;
    unsigned header = (*p)[0];
    unsigned length = (*p)[1];
    unsigned size = 2;
    if (header == 0x36 && *left >= 3) {
        length = (length << 8) | (*p)[2];
        size = 3;
    } else if (header != 0x35) {
        return 0;
    }
    if (length > *left - size) return 0;
    *p += size;
    *left -= size + length;
    return length;
}

static unsigned phone_rfcomm_channel(const unsigned char *p, unsigned size)
{
    if (!p || size < 3) return 0;
    unsigned left = ((unsigned)p[0] << 8) | p[1];
    if (left != size - 3 || p[size - 1] != 0) return 0;
    p += 2;
    unsigned list = sdp_sequence(&p, &left);
    if (left) return 0;

    unsigned channel = 0;
    while (list) {
        unsigned record = sdp_sequence(&p, &list);
        if (record < 3 || p[0] != 0x09 || p[1] != 0 || p[2] != 4) return 0;
        p += 3;
        record -= 3;
        unsigned protocols = sdp_sequence(&p, &record);
        if (record || !protocols) return 0;
        while (protocols) {
            unsigned descriptor = sdp_sequence(&p, &protocols);
            if (descriptor < 3 || p[0] != 0x19) return 0;
            if (p[1] == 0 && p[2] == 3) {
                if (descriptor != 5 || p[3] != 0x08 || !p[4] || p[4] > 30 ||
                    (channel && channel != p[4])) return 0;
                channel = p[4];
            }
            p += descriptor;
        }
    }
    return channel;
}
