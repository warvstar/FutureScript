Measured on Apple M2 Max; C is clang -O2. Best of 5 runs in one process.

| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |
|---|---|---:|---:|---:|
| fib | C | 6.0 | 6.1 | 1.00x |
| fib | fut | 11.1 | 11.1 | 1.84x |
| fib | fut wasm | 16.4 | 17.3 | 2.72x |
| leibniz | C | 45.1 | 45.1 | 1.00x |
| leibniz | fut | 56.1 | 58.6 | 1.24x |
| leibniz | fut wasm | 180.8 | 438.6 | 4.01x |
| nbody | C | 7.1 | 7.1 | 1.00x |
| nbody | fut | 21.3 | 30.4 | 3.00x |
| nbody | fut wasm | 143.5 | 155.7 | 20.24x |
| binarytrees | C | 320.1 | 321.5 | 1.00x |
| binarytrees | fut | 265.0 | 294.1 | 0.83x |
| binarytrees | fut wasm | 404.5 | 412.1 | 1.26x |
| sieve | C | 21.2 | 22.2 | 1.00x |
| sieve | fut | 86.7 | 108.1 | 4.10x |
| sieve | fut wasm | 187.0 | 283.4 | 8.83x |
| maps | C | 205.9 | 212.1 | 1.00x |
| maps | fut | 229.7 | 233.6 | 1.12x |
| maps | fut wasm | 280.7 | 340.5 | 1.36x |
| mandelbrot | C | 102.4 | 106.3 | 1.00x |
| mandelbrot | C x8 threads | 15.3 | 16.7 | 0.15x |
| mandelbrot | fut | 119.7 | 121.6 | 1.17x |
| mandelbrot | fut wasm | 128.7 | 138.9 | 1.26x |
| mandelbrot | fut x8 isolates | 17.4 | 17.8 | 0.17x |
