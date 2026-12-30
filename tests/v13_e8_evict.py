"""Select the two LFU cohorts from actual boot encodings on fresh keys."""


def keys():
    # The value layout depends on key length. Cover each decimal width of
    # every prefix used by the original calibration, hot set and pressure.
    for prefix, count in (("lfucalibration", 3000), ("lfuhot", 20), ("lfucold", 18000)):
        yield prefix + ":0"
        index = 10
        while index < count:
            yield f"{prefix}:{index}"
            index *= 10


def select(command, maximum, encoding):
    if encoding not in (b"raw", b"embstr") or maximum is None or maximum < 0:
        raise AssertionError(("missing C receipt", maximum, encoding))

    def common(size):
        payload = b"v" * size
        matched = True
        for key in keys():
            if command("SET", key, payload) != b"+OK":
                raise AssertionError(("probe insert", key, size))
            try:
                actual = command("OBJECT", "ENCODING", key)
                if actual not in (b"raw", b"embstr"):
                    raise AssertionError(("unexpected string encoding", key, actual))
                matched &= actual == encoding
            finally:
                if command("DEL", key) != b":1":
                    raise AssertionError(("probe cleanup", key))
        return matched

    # A proven prefix permits binary search. Require positive sizes for
    # both cohorts, so the mandatory empty-string case cannot certify C.
    low, high = 1, maximum + 1
    embedded = encoding == b"embstr"
    if not common(low if embedded else high):
        raise AssertionError(("no shared nonempty class", encoding, maximum))
    while low < high:
        middle = (low + high + int(embedded)) // 2
        if common(middle) == embedded:
            low = middle + int(not embedded)
        else:
            high = middle - int(embedded)
    if not common(low):
        raise AssertionError(("unstable layout", low, encoding))
    return low
