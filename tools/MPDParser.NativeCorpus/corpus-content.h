// Hash API values in order. Never include pointer values, padding, offsets,
// or unused arena bytes, since equivalent parser paths can store them differently.
static const uint64_t content_seed = UINT64_C(14695981039346656037);
static uint64_t content_fingerprint;

static void content_byte(uint8_t byte)
{
    content_fingerprint = (content_fingerprint ^ byte) * UINT64_C(1099511628211);
}

static void content_integer(uint64_t value)
{
    for (unsigned shift = 0; shift < 64; shift += 8)
        content_byte((uint8_t)(value >> shift));
}

static void content_double(double value)
{
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    content_integer(bits);
}

static void content_text(const uint8_t *bytes, int32_t length)
{
    if (length < 0 || (length && !bytes))
        fail("Invalid text in a manifest result.");
    content_integer((uint32_t)length);
    for (int32_t i = 0; i < length; ++i)
        content_byte(bytes[i]);
}

static void content_span(const uint8_t *bytes, int32_t size, int32_t offset, int32_t length)
{
    if (length == 0) {
        content_text(NULL, 0);
        return;
    }
    if (offset < 0 || length < 0 || offset > size || length > size - offset)
        fail("Invalid source span in a manifest result.");
    content_text(bytes + offset, length);
}

static void content_integers(const int64_t *fields, size_t count)
{
    for (size_t i = 0; i < count; ++i)
        content_integer((uint64_t)fields[i]);
}

#define CONTENT_INTEGERS(...) \
    content_integers((const int64_t[]){__VA_ARGS__}, sizeof((const int64_t[]){__VA_ARGS__}) / sizeof(int64_t))
