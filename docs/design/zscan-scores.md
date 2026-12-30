# ZSCAN score spelling

## Proof

A page has one gather of member identities and one emission of each matching
member. Pinned pages and direct pages both use `scan_score`. Expanded ZSCAN
alone formats a second string at the full round-trip precision of a double.
HSCAN already has its second string. SSCAN has no second string.

Let P be `numeric_limits<double>::max_digits10`. The existing general formatter
uses fixed notation for decimal exponents from -4 through P-1, with trailing
fractional zeroes and an unused decimal point removed. Each nonzero integer of
magnitude below 10^P has exponent in [0,P) and at most P digits. It has no
fractional digits to round, so formatting that integer in decimal gives
identical bytes. Positive zero also has this property. Negative zero keeps the
old formatter to retain its sign.

Check the range before conversion. Both bounds are exactly representable for
binary64 and the interval lies inside int64_t. Comparing the converted integer
back to the input rejects every fraction. Above the last consecutive integer
representable by a double, every input in range is already integral. Both
conversions write to the same bounded stack buffer and use the same RESP bulk
framing. Nonfinite scores and exponent notation keep the former conversion.
Compact scores retain their own shorter spelling.

Execution has the score at emission, after pin resolution. No shared state or
cursor changes. One identity leaves the queue for each member written. No
cross-worker wait, change to the grant, repinning or extra visit. Receive and
write back are unchanged. This applies to both engines, either protocol and
the direct paths of EXEC and scripts. On M1 through M9 P is 17 for binary64.
The base ten and the bound come from the existing wire grammar. No cache,
machine probe or workload supplies a parameter. An all-fractional page keeps
the general conversion, paying the range and integrality checks.

The S3 walk fixture compares actual RESP bytes with the old conversion for both
protocols, signs, zero, fractions, infinities and neighbours on both sides of the
precision and exponent boundaries. The scan pages model checks cursor, pin and
intervening writes. These checks assume the library implements its specified
format and do not establish the speed of either conversion.
