/* The copyright in this software is being made available under the BSD
 * Licence, included below.  This software may be subject to other third
 * party and contributor rights, including patent rights, and no such
 * rights are granted under this licence.
 *
 * Copyright (c) 2022, ISO/IEC
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * * Redistributions of source code must retain the above copyright
 *   notice, this list of conditions and the following disclaimer.
 *
 * * Redistributions in binary form must reproduce the above copyright
 *   notice, this list of conditions and the following disclaimer in the
 *   documentation and/or other materials provided with the distribution.
 *
 * * Neither the name of the ISO/IEC nor the names of its contributors
 *   may be used to endorse or promote products derived from this
 *   software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

// Helpers for trimming (by time) and cropping (by 3D box) mesh sequences.
// Semantics follow ffmpeg where they apply: -ss/-to/-t time syntax, half-open
// [start, end) selection, -t overriding -to. Header-only and C++14 clean.

#pragma once

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include "util/mesh.hpp"

namespace vmesh {
namespace trimcrop {

//============================================================================
// Small string helpers

inline std::string
trimSpaces(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return std::string();
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

inline bool
isDigits(const std::string& s) {
  if (s.empty()) return false;
  for (char c : s)
    if (c < '0' || c > '9') return false;
  return true;
}

// Parses a run of decimal digits into a non-negative int64. Fails on
// overflow or empty input.
inline bool
parseDigits(const std::string& s, int64_t& out) {
  if (!isDigits(s)) return false;
  out = 0;
  for (char c : s) {
    const int64_t d = c - '0';
    if (out > (std::numeric_limits<int64_t>::max() - d) / 10) return false;
    out = out * 10 + d;
  }
  return true;
}

// Fraction digits scaled to `scaleDigits` digits (truncated, like ffmpeg).
inline int64_t
fractionScaled(const std::string& frac, int scaleDigits) {
  int64_t v = 0;
  for (int i = 0; i < scaleDigits; ++i) {
    v *= 10;
    if (i < static_cast<int>(frac.size())) v += frac[i] - '0';
  }
  return v;
}

inline bool
mulOverflows(int64_t a, int64_t b) {
  return a != 0 && b > std::numeric_limits<int64_t>::max() / a;
}

//============================================================================
// Time parsing (ffmpeg duration syntax), result in microseconds.
//   [HH:]MM:SS[.m...]      MM and SS must be < 60, HH unbounded
//   S+[.m...][s|ms|us]
// Negative durations are rejected (they make no sense for trimming).

inline bool
parseTimeUs(const std::string& input, int64_t& us, std::string& err) {
  const std::string s = trimSpaces(input);
  if (s.empty()) {
    err = "empty time value";
    return false;
  }
  if (s[0] == '-') {
    err = "negative time '" + s + "' is not allowed";
    return false;
  }
  const std::string bad = "invalid time '" + s
                          + "' (expected [HH:]MM:SS[.frac] or "
                            "seconds[.frac][s|ms|us])";
  std::string body = s;
  std::string frac;
  if (s.find(':') != std::string::npos) {
    const size_t dot = body.find('.');
    if (dot != std::string::npos) {
      frac = body.substr(dot + 1);
      body = body.substr(0, dot);
      // "MM:SS." (empty fraction) is accepted, as av_parse_time does.
      if (!frac.empty() && !isDigits(frac)) {
        err = bad;
        return false;
      }
    }
    std::vector<std::string> parts;
    size_t                   prev = 0;
    for (;;) {
      const size_t pos = body.find(':', prev);
      parts.push_back(body.substr(prev, pos - prev));
      if (pos == std::string::npos) break;
      prev = pos + 1;
    }
    if (parts.size() < 2 || parts.size() > 3) {
      err = bad;
      return false;
    }
    int64_t h = 0, m = 0, sec = 0;
    if (parts.size() == 3 && !parseDigits(parts[0], h)) {
      err = bad;
      return false;
    }
    if (!parseDigits(parts[parts.size() - 2], m)
        || !parseDigits(parts.back(), sec)) {
      err = bad;
      return false;
    }
    if (m >= 60 || sec >= 60) {
      err = "invalid time '" + s + "': minutes and seconds must be < 60";
      return false;
    }
    // The minutes/seconds/fraction part is below 3.6e9 us.
    if (h > (std::numeric_limits<int64_t>::max() - 3600000000LL)
              / 3600000000LL) {
      err = "time '" + s + "' is too large";
      return false;
    }
    us = h * 3600000000LL + m * 60000000LL + sec * 1000000LL
         + fractionScaled(frac, 6);
    return true;
  }

  int64_t scale = 1000000;  // units -> microseconds
  int     fracDigits = 6;
  if (body.size() > 2 && body.compare(body.size() - 2, 2, "ms") == 0) {
    body.resize(body.size() - 2);
    scale      = 1000;
    fracDigits = 3;
  } else if (body.size() > 2
             && body.compare(body.size() - 2, 2, "us") == 0) {
    body.resize(body.size() - 2);
    scale      = 1;
    fracDigits = 0;
  } else if (body.size() > 1 && body.back() == 's') {
    body.resize(body.size() - 1);
  }
  const size_t dot = body.find('.');
  std::string  whole = body;
  if (dot != std::string::npos) {
    whole = body.substr(0, dot);
    frac  = body.substr(dot + 1);
    // "5." is accepted (as av_parse_time does); "." alone is not.
    if ((!frac.empty() && !isDigits(frac)) || (frac.empty() && whole.empty())) {
      err = bad;
      return false;
    }
    if (whole.empty()) whole = "0";
  }
  int64_t w = 0;
  if (!parseDigits(whole, w)) {
    err = bad;
    return false;
  }
  const int64_t f = fractionScaled(frac, fracDigits);  // < scale
  if (mulOverflows(w, scale)
      || w * scale > std::numeric_limits<int64_t>::max() - f) {
    err = "time '" + s + "' is too large";
    return false;
  }
  us = w * scale + f;
  return true;
}

inline std::string
formatSeconds(int64_t us) {
  char buf[64];
  snprintf(buf,
           sizeof(buf),
           "%lld.%06lld",
           static_cast<long long>(us / 1000000),
           static_cast<long long>(us % 1000000));
  return buf;
}

//============================================================================
// Frame rate parsing: "30", "29.97", "30000/1001". Result reduced by gcd.

inline int64_t
gcd64(int64_t a, int64_t b) {
  while (b != 0) {
    const int64_t t = a % b;
    a               = b;
    b               = t;
  }
  return a;
}

inline bool
parseFrameRate(const std::string& input,
               int64_t&           num,
               int64_t&           den,
               std::string&       err) {
  const std::string s   = trimSpaces(input);
  const std::string bad = "invalid frame rate '" + s
                          + "' (expected e.g. 30, 29.97 or 30000/1001)";
  const size_t slash = s.find('/');
  if (slash != std::string::npos) {
    if (!parseDigits(s.substr(0, slash), num)
        || !parseDigits(s.substr(slash + 1), den)) {
      err = bad;
      return false;
    }
  } else {
    const size_t dot   = s.find('.');
    std::string  whole = s, frac;
    if (dot != std::string::npos) {
      whole = s.substr(0, dot);
      frac  = s.substr(dot + 1);
      if (whole.empty()) whole = "0";
      if (!isDigits(frac) || frac.size() > 9) {
        err = bad;
        return false;
      }
    }
    int64_t w = 0, f = 0;
    if (!parseDigits(whole, w) || (!frac.empty() && !parseDigits(frac, f))) {
      err = bad;
      return false;
    }
    den = 1;
    for (size_t i = 0; i < frac.size(); ++i) den *= 10;
    if (mulOverflows(w, den)
        || w * den > std::numeric_limits<int64_t>::max() - f) {
      err = bad;
      return false;
    }
    num = w * den + f;
  }
  if (num <= 0 || den <= 0) {
    err = "frame rate must be positive: '" + s + "'";
    return false;
  }
  const int64_t g = gcd64(num, den);
  num /= g;
  den /= g;
  return true;
}

//============================================================================
// Time range -> frame range.
//
// Frame k of the source (k = 0 is the first frame) has timestamp k/fps.
// Frames with  start <= k/fps < end  are kept. start = -ss (default 0);
// end = -ss + -t if -t is given (it overrides -to, as in ffmpeg), else -to,
// else the end of the sequence. -to past the end is clamped.

struct TrimRequest {
  bool    hasSs  = false;
  bool    hasTo  = false;
  bool    hasT   = false;
  int64_t ssUs   = 0;
  int64_t toUs   = 0;
  int64_t tUs    = 0;
  int64_t fpsNum = 30;
  int64_t fpsDen = 1;
};

// ceil(timeUs * fpsNum / (fpsDen * 1e6)) for timeUs >= 0, fps > 0.
// Fails only if the result does not fit in int64.
inline bool
frameIndexCeil(int64_t timeUs, int64_t fpsNum, int64_t fpsDen, int64_t& k) {
#if defined(__SIZEOF_INT128__)
  const __int128 a = static_cast<__int128>(timeUs) * fpsNum;
  const __int128 d = static_cast<__int128>(fpsDen) * 1000000;
  const __int128 q = a / d + ((a % d) != 0 ? 1 : 0);
  if (q > std::numeric_limits<int64_t>::max()) return false;
  k = static_cast<int64_t>(q);
  return true;
#else
  // Exact while the products fit in int64; otherwise long double (only
  // reachable with extreme times or frame-rate precision).
  if (!mulOverflows(timeUs, fpsNum) && !mulOverflows(fpsDen, 1000000LL)) {
    const int64_t a = timeUs * fpsNum, d = fpsDen * 1000000LL;
    k               = a / d + ((a % d) != 0 ? 1 : 0);
    return true;
  }
  const long double q = std::ceil(static_cast<long double>(timeUs) * fpsNum
                                  / (static_cast<long double>(fpsDen) * 1e6L));
  if (q > static_cast<long double>(std::numeric_limits<int64_t>::max()))
    return false;
  k = static_cast<int64_t>(q);
  return true;
#endif
}

inline bool
resolveTrimRange(int32_t            srcFrameCount,
                 const TrimRequest& r,
                 int32_t&           kStart,
                 int32_t&           kCount,
                 std::string&       err,
                 std::string&       warn) {
  warn.clear();
  if (srcFrameCount <= 0) {
    err = "the source sequence has no frames";
    return false;
  }
  if (r.fpsNum <= 0 || r.fpsDen <= 0) {
    err = "frame rate must be positive";
    return false;
  }
  const int64_t start = r.hasSs ? r.ssUs : 0;
  bool          open  = true;  // no end given
  int64_t       end   = 0;
  if (r.hasT) {
    if (r.tUs <= 0) {
      err = "-t must be greater than 0";
      return false;
    }
    if (r.hasTo)
      warn = "-t and -to are both set; using -t (as ffmpeg does)";
    if (start > std::numeric_limits<int64_t>::max() - r.tUs) {
      err = "-ss + -t is too large";
      return false;
    }
    end  = start + r.tUs;
    open = false;
  } else if (r.hasTo) {
    if (r.toUs <= start) {
      err = "-to (" + formatSeconds(r.toUs)
            + " s) must be greater than -ss (" + formatSeconds(start)
            + " s)";
      return false;
    }
    end  = r.toUs;
    open = false;
  }
  int64_t k0 = 0, k1 = srcFrameCount;
  if (!frameIndexCeil(start, r.fpsNum, r.fpsDen, k0)) {
    err = "-ss is too large";
    return false;
  }
  if (k0 >= srcFrameCount) {
    err = "-ss (" + formatSeconds(start)
          + " s) is at or past the end of the sequence ("
          + std::to_string(srcFrameCount) + " frames)";
    return false;
  }
  if (!open) {
    int64_t kEnd = 0;
    if (!frameIndexCeil(end, r.fpsNum, r.fpsDen, kEnd)) kEnd = srcFrameCount;
    if (kEnd < k1) k1 = kEnd;
  }
  if (k1 <= k0) {
    err = "the time range [" + formatSeconds(start) + ", "
          + formatSeconds(end) + ") s contains no frame at this frame rate";
    return false;
  }
  kStart = static_cast<int32_t>(k0);
  kCount = static_cast<int32_t>(k1 - k0);
  return true;
}

}  // namespace trimcrop
}  // namespace vmesh
