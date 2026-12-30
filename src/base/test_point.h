// Places where a unit test may step in to force an interleaving (tests/v13_f1_unit.cc,
// tests/v13_c1p_resume.cc, tests/v13_b2_input.cc). In a server each is the expression itself.
#pragma once
#ifndef TOMO_TEST_BLOCKED  // the test may refuse
#define TOMO_TEST_BLOCKED(site, ...) __VA_ARGS__
#endif
#ifndef TOMO_TEST_BEFORE  // the test does something first
#define TOMO_TEST_BEFORE(site, ...) __VA_ARGS__
#endif
#ifndef TOMO_TEST_ALLOC  // the test may let the allocation fail
#define TOMO_TEST_ALLOC(site, ...) __VA_ARGS__
#endif
