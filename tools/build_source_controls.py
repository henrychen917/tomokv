#!/usr/bin/env python3
"""Checked source readers for the Makefile's climon control build."""
import argparse
from pathlib import Path

import source_tokens as cpp


def climon_mask(source):
    start, opening, end = cpp.function_span(source, 'climon-mask-word')
    signature = cpp.tokens(source[start:opening])
    body = cpp.tokens(source[opening:end])
    if (len(body) != 7 or body[:2] != ('{', 'return') or
            body[3:] != ('>>', '6', ';', '}') or
            signature[-3:] != ('uint32_t', body[2], ')')):
        raise ValueError('climon-mask-word: expected one parameter returned at shift 6')
    # Preserve the marked declaration and its identifier bindings. Only this
    # unique function body implements the deliberately broken one-word mask.
    return source[:opening] + '{ return 0; }' + source[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('control', choices=('climon-mask',))
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    source = cpp.read(args.source)
    if args.output.resolve() == args.source.resolve():
        parser.error('climon-mask requires a separate output path')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(climon_mask(source))


if __name__ == '__main__':
    main()
