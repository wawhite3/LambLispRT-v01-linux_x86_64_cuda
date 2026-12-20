# Third-party benchmark programs

The `.scm` files in this directory are Scheme translations of benchmark programs that MicroPython
v1.29.0 ships in `tests/perf_bench`:

| file | original | original authors, as credited there |
|---|---|---|
| `pystone.scm` | `misc_pystone.py` | Reinhold P. Weicker; Rick Richardson (C); Guido van Rossum (Python) |
| `nqueens.scm` | `bm_nqueens.py` | Collin Winter; Raymond Hettinger (python/pyperformance) |
| `fannkuch.scm` | `bm_fannkuch.py` | Sokolov Yura; Tupteq (python/pyperformance) |
| `pidigits.scm` | `bm_pidigits.py` | The Computer Language Benchmarks Game (python/pyperformance) |
| `hexiom.scm` | `bm_hexiom.py` | Laurent Vaucher; Armin Rigo (python/pyperformance) |

MicroPython: https://github.com/micropython/micropython
pyperformance: https://github.com/python/pyperformance

Both projects use the MIT license.  Frobenius Norm LLC claims no ownership of the original programs,
and these translations are distributed under the same terms:

> The MIT License (MIT)
>
> Copyright (c) 2013-2026 Damien P. George
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
> associated documentation files (the "Software"), to deal in the Software without restriction,
> including without limitation the rights to use, copy, modify, merge, publish, distribute,
> sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or
> substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
> NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
> NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
> DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
> OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
