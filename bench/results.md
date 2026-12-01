Measured on Apple M2 Max; C is clang -O2. Best of 5 runs in one process.

| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |
|---|---|---:|---:|---:|
| fib | C | 6.5 | 7.6 | 1.00x |
| fib | fut | 5.9 | 8.9 | 0.90x |
| fib | fut wasm | 7.9 | 26.3 | 1.21x |
| leibniz | C | 47.2 | 47.4 | 1.00x |
| leibniz | fut | 50.2 | 52.7 | 1.07x |
| leibniz | fut wasm | 50.3 | 63.9 | 1.07x |
| nbody | C | 7.5 | 8.7 | 1.00x |
| nbody | fut | 12.0 | 40.2 | 1.60x |
| nbody | fut wasm | 14.4 | 155.9 | 1.92x |
| nbody | fut typed | 12.2 | 39.6 | 1.63x |
| nbody | fut wasm typed | 15.2 | 164.0 | 2.03x |
| binarytrees | C | 338.8 | 338.8 | 1.00x |
| binarytrees | fut | 282.7 | 323.3 | 0.83x |
| binarytrees | fut wasm | 626.6 | 707.6 | 1.85x |
| sieve | C | 28.3 | 59.6 | 1.00x |
| sieve | fut | 31.9 | 39.3 | 1.12x |
| sieve | fut wasm | 38.4 | 78.2 | 1.35x |
| maps | C | 229.6 | 322.9 | 1.00x |
| maps | fut | 309.1 | 325.8 | 1.35x |
| maps | fut wasm | 402.6 | 531.3 | 1.75x |
| mandelbrot | C | 133.2 | 135.6 | 1.00x |
| mandelbrot | C x8 threads | 20.5 | 23.5 | 0.15x |
| mandelbrot | fut | 144.8 | 148.8 | 1.09x |
| mandelbrot | fut wasm | 146.0 | 191.9 | 1.10x |
| mandelbrot | fut typed | 154.9 | 165.9 | 1.16x |
| mandelbrot | fut wasm typed | 141.9 | 254.9 | 1.07x |
| mandelbrot | fut x8 isolates | 21.5 | 21.5 | 0.16x |
