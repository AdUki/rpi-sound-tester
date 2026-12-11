#include "util/real_fft.h"

#include <cmath>
#include <stdexcept>

namespace st {

namespace {

// One stage's butterflies over one group: a = a + w b, b = a - w b. The arrays never overlap, so
// the loop vectorizes.
inline void butterflies(float* __restrict ar, float* __restrict ai, float* __restrict br,
                        float* __restrict bi, const float* __restrict wr,
                        const float* __restrict wi, size_t h) {
  for (size_t j = 0; j < h; ++j) {
    const float tr = br[j] * wr[j] - bi[j] * wi[j];
    const float ti = br[j] * wi[j] + bi[j] * wr[j];
    br[j] = ar[j] - tr;
    bi[j] = ai[j] - ti;
    ar[j] += tr;
    ai[j] += ti;
  }
}

}  // namespace

RealFft::RealFft(size_t n) : n_(n), m_(n / 2) {
  if (n < 8 || (n & (n - 1)) != 0) throw std::invalid_argument("RealFft: n must be a power of two >= 8");
  unsigned bits = 0;
  while ((size_t{1} << bits) < m_) ++bits;
  for (size_t i = 0; i < m_; ++i) {
    size_t r = 0;
    for (unsigned b = 0; b < bits; ++b) r |= ((i >> b) & 1u) << (bits - 1 - b);
    if (r > i) {
      swaps_.push_back(static_cast<uint32_t>(i));
      swaps_.push_back(static_cast<uint32_t>(r));
    }
  }
  tw_re_.assign(m_, 1.0f);
  tw_im_.assign(m_, 0.0f);
  for (size_t h = 1; h < m_; h <<= 1) {
    for (size_t j = 0; j < h; ++j) {
      const double a = -M_PI * static_cast<double>(j) / static_cast<double>(h);
      tw_re_[h - 1 + j] = static_cast<float>(std::cos(a));
      tw_im_[h - 1 + j] = static_cast<float>(std::sin(a));
    }
  }
  sp_re_.resize(m_ / 2 + 1);
  sp_im_.resize(m_ / 2 + 1);
  for (size_t k = 0; k <= m_ / 2; ++k) {
    const double a = -2.0 * M_PI * static_cast<double>(k) / static_cast<double>(n_);
    sp_re_[k] = static_cast<float>(std::cos(a));
    sp_im_[k] = static_cast<float>(std::sin(a));
  }
}

void RealFft::complex_fft(float* re, float* im) const {
  const size_t m = m_;
  for (size_t s = 0; s < swaps_.size(); s += 2) {
    const uint32_t i = swaps_[s], j = swaps_[s + 1];
    std::swap(re[i], re[j]);
    std::swap(im[i], im[j]);
  }
  // h = 1: w = 1.
  for (size_t i = 0; i < m; i += 2) {
    const float tr = re[i + 1], ti = im[i + 1];
    re[i + 1] = re[i] - tr;
    im[i + 1] = im[i] - ti;
    re[i] += tr;
    im[i] += ti;
  }
  // h = 2: w = 1, -i.
  for (size_t i = 0; i < m; i += 4) {
    float tr = re[i + 2], ti = im[i + 2];
    re[i + 2] = re[i] - tr;
    im[i + 2] = im[i] - ti;
    re[i] += tr;
    im[i] += ti;
    tr = im[i + 3];
    ti = -re[i + 3];
    re[i + 3] = re[i + 1] - tr;
    im[i + 3] = im[i + 1] - ti;
    re[i + 1] += tr;
    im[i + 1] += ti;
  }
  for (size_t h = 4; h < m; h <<= 1) {
    const float* wr = tw_re_.data() + h - 1;
    const float* wi = tw_im_.data() + h - 1;
    for (size_t s = 0; s < m; s += 2 * h)
      butterflies(re + s, im + s, re + s + h, im + s + h, wr, wi, h);
  }
}

void RealFft::forward(const float* x, float* re, float* im) const {
  const size_t m = m_;
  for (size_t i = 0; i < m; ++i) {
    re[i] = x[2 * i];
    im[i] = x[2 * i + 1];
  }
  complex_fft(re, im);
  // Z = E + iO, E and O the transforms of the even and odd samples; X[k] = E[k] + W^k O[k], and
  // X[m-k] = conj(E[k] - W^k O[k]).
  for (size_t k = 1; k <= m / 2; ++k) {
    const size_t j = m - k;
    const float zrk = re[k], zik = im[k], zrj = re[j], zij = im[j];
    const float er = 0.5f * (zrk + zrj), ei = 0.5f * (zik - zij);
    const float orr = 0.5f * (zik + zij), oi = -0.5f * (zrk - zrj);
    const float wr = sp_re_[k], wi = sp_im_[k];
    const float tr = wr * orr - wi * oi, ti = wr * oi + wi * orr;
    re[k] = er + tr;
    im[k] = ei + ti;
    re[j] = er - tr;
    im[j] = ti - ei;
  }
  const float z0r = re[0], z0i = im[0];
  re[0] = z0r + z0i;
  im[0] = 0.0f;
  re[m] = z0r - z0i;
  im[m] = 0.0f;
}

void RealFft::inverse(float* re, float* im, float* x) const {
  const size_t m = m_;
  {
    const float x0 = re[0], xm = re[m];
    re[0] = 0.5f * (x0 + xm);
    im[0] = 0.5f * (x0 - xm);
  }
  for (size_t k = 1; k <= m / 2; ++k) {
    const size_t j = m - k;
    const float xrk = re[k], xik = im[k], xrj = re[j], xij = im[j];
    const float er = 0.5f * (xrk + xrj), ei = 0.5f * (xik - xij);
    const float dr = 0.5f * (xrk - xrj), di = 0.5f * (xik + xij);
    const float wr = sp_re_[k], wi = sp_im_[k];
    const float orr = wr * dr + wi * di, oi = wr * di - wi * dr;  // W^-k D
    re[k] = er - oi;
    im[k] = ei + orr;
    re[j] = er + oi;
    im[j] = orr - ei;
  }
  complex_fft(im, re);  // swapped: the unscaled inverse
  for (size_t i = 0; i < m; ++i) {
    x[2 * i] = re[i];
    x[2 * i + 1] = im[i];
  }
}

}  // namespace st
