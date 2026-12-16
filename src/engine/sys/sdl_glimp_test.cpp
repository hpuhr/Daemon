/*
===========================================================================
Daemon BSD Source Code
Copyright (c) 2026, Daemon Developers
All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
    * Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
    * Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
    * Neither the name of the Daemon developers nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL DAEMON DEVELOPERS BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
===========================================================================
*/

#include <gtest/gtest.h>

#include "common/Common.h"

#include "engine/renderer/tr_local.h"

namespace {

TEST(GLimpTest, OutOfGraphicsMemory)
{
    // GLX on an NVIDIA card whose memory other programs fill
    EXPECT_TRUE(GLimp_IsOutOfGraphicsMemory(
        "Could not make GL context current: BadAlloc (insufficient resources for operation)"));
    EXPECT_TRUE(GLimp_IsOutOfGraphicsMemory(
        "Could not create EGL context (call to eglCreateContext failed, reporting an error of EGL_BAD_ALLOC)"));
}

TEST(GLimpTest, OtherContextFailures)
{
    EXPECT_FALSE(GLimp_IsOutOfGraphicsMemory("Could not create GL context: GLXBadFBConfig"));
    EXPECT_FALSE(GLimp_IsOutOfGraphicsMemory("Could not create GL context: BadValue (integer parameter out of range for operation)"));
    EXPECT_FALSE(GLimp_IsOutOfGraphicsMemory(""));
}

} // namespace
