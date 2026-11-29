Measured on Apple M2 Max; C is clang -O2. Best of 5 runs in one process.

| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |
|---|---|---:|---:|---:|
| fib | C | 6.2 | 6.3 | 1.00x |
| fib | fut | 11.2 | 11.9 | 1.81x |
| fib | fut wasm | 16.2 | 17.6 | 2.62x |
| leibniz | C | 44.8 | 44.9 | 1.00x |
| leibniz | fut | 55.8 | 91.3 | 1.24x |
| leibniz | fut wasm | 182.7 | 438.9 | 4.08x |
| nbody | C | 7.0 | 7.2 | 1.00x |
| nbody | fut | 20.7 | 59.9 | 2.95x |
| nbody | fut wasm | 143.0 | 151.4 | 20.37x |
| binarytrees | C | 317.5 | 317.5 | 1.00x |
| binarytrees | fut | 270.5 | 273.8 | 0.85x |
| binarytrees | fut wasm | 409.4 | 417.8 | 1.29x |
| sieve | C | 20.9 | 23.0 | 1.00x |
| sieve | fut | 88.8 | 137.3 | 4.25x |
| sieve | fut wasm | 179.5 | 284.0 | 8.59x |
| maps | C | 221.0 | 221.0 | 1.00x |
| maps | fut | 237.4 | 243.8 | 1.07x |
| maps | fut wasm | 284.3 | 342.0 | 1.29x |
| mandelbrot | C | 104.3 | 105.8 | 1.00x |
| mandelbrot | C x8 threads | 14.9 | 16.8 | 0.14x |
| mandelbrot | fut | 119.7 | 120.1 | 1.15x |
| mandelbrot | fut wasm | 129.4 | 138.4 | 1.24x |
| mandelbrot | fut x8 isolates | 17.9 | 18.1 | 0.17x |
