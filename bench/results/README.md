# Benchmark results

Made by `bench/bench.py` (how to rerun it is at the top of that file);
each JSON here has every point, the versions of everything involved and
the SHA-256 of each picture. The tables below are `bench.py report`.

How to read them, and what they do not say:

- BD-rate is against AVIF (libavif 1.4 + libaom, speed 4, 4:4:4): the
  mean change in bytes for the same quality over the stated interval,
  negative meaning fewer bytes than AVIF. "fewer bytes" counts the
  pictures where the codec beat AVIF; a picture whose two curves do not
  cover half the interval is left out, so counts can be under the set's
  size.
- SSIMULACRA2 is a Python port (the `ssimulacra2` package), Butteraugli
  is libjxl 0.7's: the reference binaries of a current libjxl could not
  be run where this was made. They are what every number here rests on.
- Every encoder runs on one thread at one speed setting. AVIF and JPEG
  XL have slower settings that gain a few percent; NVDR's `--directional`
  is its slow setting.
- NVDR's default (`nvdr`) is progressive: any prefix of the file shows
  the whole picture. `nvdr-dir` gives that up for size.
- Five photographs are not a test set. The two noisy night shots weigh
  as much as the other three, which is why means and medians part.

## Camera photographs (5, central 1536 x 1024 crops)



NVDR c8033d9d6640, libavif 1.4.0, libjxl 0.11.2, libwebp 1.6.0, libjpeg-turbo 3.1.3/8.0; one thread each.


**BD-rate against avif, ssimulacra2 50 to 85** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | +1.4% | -14.8% | 3/5 |
| nvdr-dir | -8.3% | -11.4% | 4/5 |
| nvdr-psnr | +31.0% | +21.8% | 0/5 |
| avif420 | +1.6% | +1.4% | 2/4 |
| jxl | -3.2% | -13.6% | 3/5 |
| webp | +48.4% | +48.5% | 0/4 |
| jpeg | +79.6% | +79.5% | 0/4 |

**BD-rate against avif, butteraugli 0.8 to 3** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | -13.7% | -25.2% | 3/5 |
| nvdr-dir | -19.9% | -20.5% | 5/5 |
| nvdr-psnr | +25.7% | +6.4% | 1/5 |
| avif420 | +2.0% | -0.8% | 2/4 |
| jxl | -11.0% | -12.6% | 4/5 |
| webp | +41.2% | +42.3% | 0/4 |
| jpeg | +82.8% | +76.1% | 0/4 |

**BD-rate against avif, psnr_y 30 to 42** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | +33.6% | +33.6% | 0/1 |
| nvdr-dir | +13.6% | +10.6% | 0/4 |
| nvdr-psnr | +0.4% | +0.0% | 1/3 |
| avif420 | -10.0% | -11.0% | 5/5 |
| jxl | +23.4% | +17.9% | 0/4 |
| webp | +29.4% | +19.2% | 0/4 |
| jpeg | +63.7% | +52.1% | 0/5 |

**Bits per pixel to reach ssimulacra2 60, 70, 80** (geometric mean over the pictures every codec reaches it on; their number in brackets, so columns over different pictures do not compare)

| codec | 60 (5) | 70 (4) | 80 (2) |
|---|---|---|---|
| nvdr | 0.348 | 0.535 | 0.528 |
| nvdr-dir | 0.319 | 0.505 | 0.400 |
| nvdr-psnr | 0.484 | 0.646 | 0.450 |
| avif | 0.370 | 0.528 | 0.411 |
| avif420 | 0.438 | 0.541 | 0.413 |
| jxl | 0.348 | 0.493 | 0.475 |
| webp | 0.639 | 0.764 | 0.642 |
| jpeg | 0.702 | 0.907 | 0.804 |

**Bits per pixel to reach butteraugli 2.5, 1.5, 1** (geometric mean over the pictures every codec reaches it on; their number in brackets, so columns over different pictures do not compare)

| codec | 2.5 (4) | 1.5 (4) | 1 (2) |
|---|---|---|---|
| nvdr | 0.232 | 0.694 | 0.794 |
| nvdr-dir | 0.222 | 0.650 | 0.635 |
| nvdr-psnr | 0.283 | 0.832 | 0.764 |
| avif | 0.279 | 0.754 | 0.881 |
| avif420 | 0.275 | 0.825 | 0.838 |
| jxl | 0.260 | 0.636 | 0.687 |
| webp | 0.400 | 1.089 | 1.052 |
| jpeg | 0.535 | 1.288 | 1.140 |

**Seconds per megapixel, one thread** (median over pictures and qualities)

| codec | encode | decode |
|---|---|---|
| nvdr | 1.15 | 0.076 |
| nvdr-dir | 30.07 | 0.075 |
| nvdr-psnr | 31.46 | 0.066 |
| avif | 3.24 | 0.014 |
| avif420 | 2.50 | 0.011 |
| jxl | 0.43 | 0.024 |
| webp | 0.11 | 0.007 |
| jpeg | 0.01 | 0.003 |


## Kodak (24 pictures, 768 x 512)

Run by a separate session on NVDR ebec847 (the same codec as now) with
the quality ranges of that commit, a little narrower than today's
(NVDR q 8 to 60, AVIF 30 to 93): the curves still cover the intervals.
CLIC 2020 has not been run yet.



NVDR ebec84761fcf, libavif 1.4.0, libjxl 0.11.2, libwebp 1.6.0, libjpeg-turbo 3.1.3/8.0; one thread each.


**BD-rate against avif, ssimulacra2 50 to 85** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | +21.4% | +20.1% | 0/24 |
| nvdr-dir | +3.4% | +4.2% | 7/24 |
| nvdr-psnr | +19.6% | +19.0% | 0/24 |
| avif420 | +2.5% | +2.2% | 0/24 |
| jxl | +20.0% | +16.6% | 0/24 |
| webp | +36.1% | +35.9% | 0/24 |
| jpeg | +66.0% | +61.1% | 0/24 |

**BD-rate against avif, butteraugli 0.8 to 3** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | +5.4% | +4.2% | 5/24 |
| nvdr-dir | -6.8% | -7.9% | 21/24 |
| nvdr-psnr | +11.3% | +10.5% | 0/24 |
| avif420 | -0.8% | -1.1% | 17/24 |
| jxl | +10.8% | +8.9% | 0/24 |
| webp | +21.1% | +19.4% | 0/24 |
| jpeg | +53.3% | +49.8% | 0/24 |

**BD-rate against avif, psnr_y 30 to 42** (mean over pictures; median; pictures where it needs fewer bytes)

| codec | mean | median | fewer bytes |
|---|---|---|---|
| nvdr | +17.1% | +16.9% | 0/24 |
| nvdr-dir | -7.9% | -8.2% | 22/24 |
| nvdr-psnr | -14.8% | -15.3% | 24/24 |
| avif420 | -3.7% | -3.5% | 24/24 |
| jxl | +34.9% | +29.0% | 0/24 |
| webp | +17.3% | +16.8% | 0/24 |
| jpeg | +81.3% | +79.7% | 0/24 |

**Bits per pixel to reach ssimulacra2 60, 70, 80** (geometric mean over the pictures every codec reaches it on; their number in brackets, so columns over different pictures do not compare)

| codec | 60 (24) | 70 (24) | 80 (23) |
|---|---|---|---|
| nvdr | 0.586 | 0.840 | 1.381 |
| nvdr-dir | 0.501 | 0.719 | 1.168 |
| nvdr-psnr | 0.591 | 0.833 | 1.303 |
| avif | 0.486 | 0.694 | 1.127 |
| avif420 | 0.497 | 0.711 | 1.164 |
| jxl | 0.597 | 0.832 | 1.293 |
| webp | 0.672 | 0.940 | 1.480 |
| jpeg | 0.820 | 1.129 | 1.767 |

**Bits per pixel to reach butteraugli 2.5, 1.5, 1** (geometric mean over the pictures every codec reaches it on; their number in brackets, so columns over different pictures do not compare)

| codec | 2.5 (24) | 1.5 (24) | 1 (9) |
|---|---|---|---|
| nvdr | 0.467 | 0.956 | 2.059 |
| nvdr-dir | 0.409 | 0.855 | 1.926 |
| nvdr-psnr | 0.496 | 1.004 | 2.136 |
| avif | 0.438 | 0.903 | 2.071 |
| avif420 | 0.435 | 0.893 | 2.090 |
| jxl | 0.510 | 0.984 | 2.011 |
| webp | 0.545 | 1.091 | 2.251 |
| jpeg | 0.690 | 1.354 | 2.813 |

**Seconds per megapixel, one thread** (median over pictures and qualities)

| codec | encode | decode |
|---|---|---|
| nvdr | 0.62 | 0.085 |
| nvdr-dir | 22.35 | 0.083 |
| nvdr-psnr | 23.56 | 0.071 |
| avif | 3.21 | 0.016 |
| avif420 | 2.58 | 0.014 |
| jxl | 0.36 | 0.026 |
| webp | 0.18 | 0.009 |
| jpeg | 0.01 | 0.004 |

