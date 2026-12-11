#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace st {

// A real FFT of a power-of-two length n (>= 8) that never allocates once built, for the audio
// thread (pocketfft mallocs a work array on every call). An n/2-point complex radix-2 FFT on
// separate re/im arrays, in place, with the real split around it.
//
// const and reentrant: no scratch inside; any number of threads may share one instance. Every
// buffer is the caller's.
class RealFft {
 public:
  explicit RealFft(size_t n);  // allocates the tables

  size_t size() const { return n_; }

  // x: n samples. re/im: n/2 + 1 bins each, X[k] = sum x[i] e^(-2 pi i k i / n) (unscaled).
  void forward(const float* x, float* re, float* im) const;
  // re/im: n/2 + 1 bins (clobbered). x: n samples, (n/2) times the inverse transform, so
  // inverse(forward(x)) == (n/2) * x. The imaginary parts of bins 0 and n/2 are ignored.
  void inverse(float* re, float* im, float* x) const;

 private:
  // The n/2-point complex DFT of (re, im) in place, unscaled. Called with re and im swapped it is
  // the inverse.
  void complex_fft(float* re, float* im) const;

  size_t n_, m_;
  std::vector<uint32_t> swaps_;          // bit-reversal pairs (i < j), flattened
  std::vector<float> tw_re_, tw_im_;     // stage h (half size): at h - 1 + j, e^(-2 pi i j / 2h)
  std::vector<float> sp_re_, sp_im_;     // the split's e^(-2 pi i k / n), k in [0, n/4]
};

}  // namespace st
