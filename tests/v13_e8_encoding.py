"""Independent physical string layout checks for the release size rule."""


INLINE_CAP = 1024


def good_size(n):
    """jemalloc classes for the small allocations in these batteries."""
    if n == 0:
        return 0
    if n <= 8:
        return 8
    if n <= 128:
        return (n + 15) & ~15
    step = 1 << ((n - 1).bit_length() - 3)
    return (n + step - 1) & ~(step - 1)


def encoding(server, key_bytes, size, *, ttl=False, db=0):
    """New noninteger value. ttl means physical space, even after PERSIST."""
    header = 8 + key_bytes + (4 if db or key_bytes >= 255 else 0) + (8 if ttl else 0)
    assert "inline_boot_status" not in server and "inline_max" not in server
    one = good_size(header + size)
    two = good_size(header + 8) + good_size(size)
    return b"embstr" if size <= INLINE_CAP and 4 * one <= 5 * two else b"raw"
