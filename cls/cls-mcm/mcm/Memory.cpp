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

// Adapted for cls-mcm: portable calloc/free only, throws std::bad_alloc on
// allocation failure (caught in ClsMain and mapped to CLS_ERROR_NOT_ENOUGH_MEMORY).

#include <cstdlib>
#include <cstring>
#include <new>

#include "Memory.hpp"
#include "Util.hpp"

MemMap::MemMap() : storage(nullptr), size(0) {
}

MemMap::~MemMap() {
  release();
}

void MemMap::resize(size_t bytes) {
  if (bytes == size) {
    if (size != 0) {
      std::memset(storage, 0, size);
    }
    return;
  }
  release();
  size = bytes;
  if (size != 0) {
    storage = std::calloc(1, size);
    if (storage == nullptr) {
      size = 0;
      throw std::bad_alloc();
    }
  }
}

void MemMap::release() {
  if (storage != nullptr) {
    std::free(storage);
    storage = nullptr;
  }
  size = 0;
}

void MemMap::zero() {
  if (storage != nullptr && size != 0) {
    std::memset(storage, 0, size);
  }
}
