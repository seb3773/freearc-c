/*	MCM file compressor

  Copyright (C) 2013, Google Inc.
  Authors: Mathieu Chartier

  LICENSE

    This file is part of the MCM file compressor.

    MCM is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    MCM is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with MCM.  If not, see <http://www.gnu.org/licenses/>.
*/

// Adapted for cls-mcm: only the generic Compressor interface is kept
// (the CLI helpers and file-based classes were dropped).

#ifndef _COMPRESS_HPP_
#define _COMPRESS_HPP_

#include <cstdint>
#include <cstddef>

#include "Stream.hpp"
#include "Util.hpp"

// Generic compressor interface.
class Compressor {
public:
  enum Type {
    kTypeStore,
    kTypeCMTurbo,
    kTypeCMFast,
    kTypeCMMid,
    kTypeCMHigh,
    kTypeCMMax,
    kTypeCMSimple,
  };

  virtual bool setOpt(uint32_t opt) {
    (void)opt;
    return true;
  }
  virtual bool setOpts(size_t* opts) {
    (void)opts;
    return true;
  }
  virtual uint32_t getOpt() const {
    return 0;
  }
  virtual void setMemUsage(uint32_t level) {
    (void)level;
  }
  virtual bool failed() {
    return false;
  }
  // Compress max_count bytes.
  virtual void compress(Stream* in, Stream* out, uint64_t max_count = 0xFFFFFFFFFFFFFFFFULL) = 0;
  // Decompress max_count bytes, the calls must line up.
  virtual void decompress(Stream* in, Stream* out, uint64_t max_count = 0xFFFFFFFFFFFFFFFFULL) = 0;
  virtual ~Compressor() {
  }
};

#endif
