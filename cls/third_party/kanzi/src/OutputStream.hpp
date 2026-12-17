/*
Copyright 2011-2026 Frederic Langlet
Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
you may obtain a copy of the License at

                http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
*/

#pragma once
#ifndef knz_OutputStream
#define knz_OutputStream

#ifdef KANZI_LEAN_IO
#include "util/lean_streams.hpp"
#else
#include <ostream>
#endif

namespace kanzi
{
#ifdef KANZI_LEAN_IO
   typedef ostream OutputStream;
#else
   // Maps to ostream
   typedef std::ostream OutputStream;
#endif
}
#endif

