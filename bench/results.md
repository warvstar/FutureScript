Measured on Apple M2 Max; C is clang -O2. Best of 5 runs in one process.

| Benchmark | Implementation | Best (ms) | First run (ms) | vs C |
|---|---|---:|---:|---:|
| fib | C | 6.1 | 6.3 | 1.00x |
| fib | fut | 12.2 | 12.5 | 2.00x |
| fib | fut wasm | 16.7 | 17.5 | 2.74x |
| leibniz | C | 45.7 | 45.7 | 1.00x |
| leibniz | fut | 90.3 | 93.3 | 1.98x |
| leibniz | fut wasm | 183.2 | 444.3 | 4.01x |
| nbody | C | 7.2 | 7.2 | 1.00x |
| nbody | fut | 137.9 | 138.9 | 19.19x |
| nbody | fut wasm | 144.7 | 155.8 | 20.13x |
| binarytrees | C | 317.5 | 323.6 | 1.00x |
| binarytrees | fut | 317.7 | 322.1 | 1.00x |
| binarytrees | fut wasm | 410.0 | 415.2 | 1.29x |
| sieve | C | 21.3 | 22.3 | 1.00x |
| sieve | fut | 122.2 | 139.8 | 5.73x |
| sieve | fut wasm | 187.7 | 284.2 | 8.80x |
| maps | C | 201.4 | 214.1 | 1.00x |
| maps | fut | 235.8 | 240.6 | 1.17x |
| maps | fut wasm | 280.5 | 349.5 | 1.39x |
| mandelbrot | C | 99.7 | 99.7 | 1.00x |
| mandelbrot | C x8 threads | 15.2 | 15.3 | 0.15x |
| mandelbrot | fut | 127.9 | 129.6 | 1.28x |
| mandelbrot | fut wasm | 128.4 | 136.8 | 1.29x |
| mandelbrot | fut x8 isolates | 17.9 | 18.5 | 0.18x |
