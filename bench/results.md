Measured on Apple M2 Max; C is clang -O2. Best of 5 runs in one process.

| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |
|---|---|---:|---:|---:|
| fib | C | 6.4 | 6.5 | 1.00x |
| fib | fut | 5.8 | 6.3 | 0.91x |
| fib | fut wasm | 7.9 | 24.4 | 1.24x |
| leibniz | C | 46.4 | 46.4 | 1.00x |
| leibniz | fut | 48.5 | 62.5 | 1.04x |
| leibniz | fut wasm | 48.8 | 65.8 | 1.05x |
| nbody | C | 7.4 | 7.4 | 1.00x |
| nbody | fut | 12.2 | 27.1 | 1.65x |
| nbody | fut wasm | 12.7 | 156.8 | 1.72x |
| nbody | fut typed | 12.6 | 40.6 | 1.71x |
| nbody | fut wasm typed | 14.0 | 91.6 | 1.89x |
| binarytrees | C | 333.1 | 335.4 | 1.00x |
| binarytrees | fut | 273.6 | 322.2 | 0.82x |
| binarytrees | fut wasm | 563.0 | 623.2 | 1.69x |
| sieve | C | 22.2 | 23.8 | 1.00x |
| sieve | fut | 31.0 | 36.8 | 1.40x |
| sieve | fut wasm | 36.3 | 87.8 | 1.64x |
| maps | C | 196.2 | 196.2 | 1.00x |
| maps | fut | 233.8 | 268.4 | 1.19x |
| maps | fut wasm | 270.7 | 403.7 | 1.38x |
| mandelbrot | C | 108.5 | 108.5 | 1.00x |
| mandelbrot | C x8 threads | 19.2 | 19.2 | 0.18x |
| mandelbrot | fut | 122.3 | 126.0 | 1.13x |
| mandelbrot | fut wasm | 121.3 | 168.7 | 1.12x |
| mandelbrot | fut typed | 117.8 | 125.9 | 1.09x |
| mandelbrot | fut wasm typed | 119.0 | 174.0 | 1.10x |
| mandelbrot | fut x8 isolates | 20.5 | 24.0 | 0.19x |
