# Third-party notices

Stillmic's own license is in [LICENSE](LICENSE).

## DeepFilterNet

`Resources/dfn3.weights` holds the official DeepFilterNet3 model weights, converted to a flat file by `tools/export_weights.py` with no changes to their values. `Sources/CDFN/dfn.c` is a C port of DeepFilterNet's inference code (libDF). DeepFilterNet is by Hendrik Schröter and others: <https://github.com/Rikorose/DeepFilterNet>.

DeepFilterNet is dual-licensed under MIT or Apache-2.0, at your option. Stillmic uses it under the MIT license:

```
The MIT License (MIT)
Copyright (c) 2021 Hendrik Schröter

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
the Software, and to permit persons to whom the Software is furnished to do,
subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
