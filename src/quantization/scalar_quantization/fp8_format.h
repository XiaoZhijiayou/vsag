// Copyright 2024-present the vsag project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#pragma once

#include <cstdint>
#include <cstring>

namespace vsag {

// CoNSE E4M3 differs from E4M3FN: 0x01 is 9/1024, and 0x7f is infinity.
// Both the CPU quantizer and SDK adapter use this exact wire format.
struct FP8Format {
    using Code = uint8_t;
    static constexpr const char* TYPE_NAME = "fp8";

    static Code
    Encode(float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        const auto sign = static_cast<Code>((bits >> 24) & 0x80);
        const auto mag = bits & 0x7fffffffU;
        if (mag <= 0x3b900000U) {  // halfway between zero and 9/1024
            return sign;
        }
        if (mag <= 0x3c100000U) {
            return sign | 1;
        }
        if (mag >= 0x43e00000U) {  // saturate finite overflow at 448
            return sign | (mag == 0x7f800000U ? 0x7f : 0x7e);
        }
        // Round to nearest, ties to even, then change the exponent bias from 127 to 7.
        const auto rounded = (mag + 0x7ffffU + ((mag >> 20) & 1U)) >> 20;
        return static_cast<Code>(sign | (rounded - (120U << 3)));
    }

    static float
    Decode(Code code) {
        const uint32_t mag = code & 0x7fU;
        const uint32_t sign = static_cast<uint32_t>(code & 0x80U) << 24;
        const uint32_t biased = (mag + (120U << 3)) << 20;
        const uint32_t bits = sign | (mag == 0 ? 0U : mag == 127 ? 0x7f800000U : biased);
        float value;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    static float
    ComputeIP(const Code* a, const Code* b, uint64_t dim) {
        float result = 0;
        for (uint64_t i = 0; i < dim; ++i) {
            result += Decode(a[i]) * Decode(b[i]);
        }
        return result;
    }

    static float
    ComputeL2Sqr(const Code* a, const Code* b, uint64_t dim) {
        float result = 0;
        for (uint64_t i = 0; i < dim; ++i) {
            const float delta = Decode(a[i]) - Decode(b[i]);
            result += delta * delta;
        }
        return result;
    }
};

}  // namespace vsag
