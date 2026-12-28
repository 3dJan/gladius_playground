#include "InstrumentedCpuOps.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace gladius::nodes
{
    float InstrumentedCpuVisitor::Instruction::evaluate(std::vector<float> const & values) const
    {
        auto const [a, b, c, d] =
          std::array{values[inputs[0]], values[inputs[1]], values[inputs[2]], values[inputs[3]]};
        switch (op)
        {
        case Op::Constant:
            return literal;
        case Op::Copy:
            return a;
        case Op::Add:
            return a + b;
        case Op::Subtract:
            return a - b;
        case Op::Multiply:
            return a * b;
        case Op::Divide:
            return a / b;
        case Op::Min:
            return b < a ? b : a;
        case Op::Max:
            return a < b ? b : a;
        case Op::Abs:
            return std::abs(a);
        case Op::Sqrt:
            return std::sqrt(a);
        case Op::BoxExteriorLength:
            return std::sqrt(a * a + b * b + c * c);
        case Op::Pow:
            return std::pow(a, b);
        case Op::Sin:
            return std::sin(a);
        case Op::Cos:
            return std::cos(a);
        case Op::Tan:
            return std::tan(a);
        case Op::Asin:
            return std::asin(a);
        case Op::Acos:
            return std::acos(a);
        case Op::Atan:
            return std::atan(a);
        case Op::Atan2:
            return std::atan2(a, b);
        case Op::Sinh:
            return std::sinh(a);
        case Op::Cosh:
            return std::cosh(a);
        case Op::Tanh:
            return std::tanh(a);
        case Op::Exp:
            return std::exp(a);
        case Op::Log:
            return std::log(a);
        case Op::Log2:
            return std::log2(a);
        case Op::Log10:
            return std::log10(a);
        case Op::Fmod:
            return std::fmod(a, b);
        case Op::WgslFmod:
            return a - b * std::trunc(a / b);
        case Op::Mod:
            return a - b * std::floor(a / b);
        case Op::Round:
            return std::round(a);
        case Op::RoundEven:
        {
            float const rounded = std::round(a);
            return std::abs(a - rounded) == 0.5f && std::fmod(rounded, 2.f) != 0.f
                     ? std::trunc(a)
                     : rounded;
        }
        case Op::Ceil:
            return std::ceil(a);
        case Op::Floor:
            return std::floor(a);
        case Op::Sign:
            return static_cast<float>((a > 0.f) - (a < 0.f));
        case Op::Fract:
            return std::fmin(a - std::floor(a), std::nextafter(1.f, 0.f));
        case Op::WgslFract:
            return a - std::floor(a);
        case Op::Mix:
            return a + (b - a) * c;
        case Op::Clamp:
            return std::fmin(std::fmax(a, b), c);
        case Op::Select:
            return a < b ? c : d;
        case Op::Sample:
            break;
        }
        throw std::logic_error("Unknown CPU evaluator operation");
    }

    std::array<float, 4>
    InstrumentedCpuVisitor::Instruction::differentiate(std::vector<float> const & values,
                                                       float const result,
                                                       float const seamTolerance) const
    {
        float const a = values[inputs[0]];
        float const b = values[inputs[1]];
        float const c = values[inputs[2]];
        float const undefined = std::numeric_limits<float>::quiet_NaN();
        switch (op)
        {
        case Op::Constant:
            return {};
        case Op::Copy:
            return {1.f};
        case Op::Add:
            return {1.f, 1.f};
        case Op::Subtract:
            return {1.f, -1.f};
        case Op::Multiply:
            return {b, a};
        case Op::Divide:
            return {1.f / b, -a / (b * b)};
        case Op::Min:
        case Op::Max:
        {
            float const margin = op == Op::Min ? b - a : a - b;
            if (seamTolerance > 0.f && std::abs(margin) < seamTolerance)
            {
                float const blend = margin / seamTolerance;
                float const first = 0.5f + blend * (0.75f - 0.25f * blend * blend);
                return {first, 1.f - first};
            }
            return margin >= 0.f ? std::array<float, 4>{1.f} : std::array<float, 4>{0.f, 1.f};
        }
        case Op::Abs:
            return {static_cast<float>((a > 0.f) - (a < 0.f))};
        case Op::Sqrt:
            return {result > 0.f ? 0.5f / result : undefined};
        case Op::BoxExteriorLength:
            // At zero, the box's interior term supplies the face derivative.
            return result == 0.f ? std::array<float, 4>{}
                                 : std::array<float, 4>{a / result, b / result, c / result};
        case Op::Pow:
            return {b == 0.f ? 0.f : b * std::pow(a, b - 1.f),
                    a > 0.f ? result * std::log(a) : undefined};
        case Op::Sin:
            return {std::cos(a)};
        case Op::Cos:
            return {-std::sin(a)};
        case Op::Tan:
            return {1.f + result * result};
        case Op::Asin:
            return {1.f / std::sqrt(1.f - a * a)};
        case Op::Acos:
            return {-1.f / std::sqrt(1.f - a * a)};
        case Op::Atan:
            return {1.f / (1.f + a * a)};
        case Op::Atan2:
            return {b / (a * a + b * b), -a / (a * a + b * b)};
        case Op::Sinh:
            return {std::cosh(a)};
        case Op::Cosh:
            return {std::sinh(a)};
        case Op::Tanh:
            return {1.f - result * result};
        case Op::Exp:
            return {result};
        case Op::Log:
            return {1.f / a};
        case Op::Log2:
            return {1.f / (a * std::log(2.f))};
        case Op::Log10:
            return {1.f / (a * std::log(10.f))};
        case Op::Fmod:
        case Op::WgslFmod:
            return {1.f, -std::trunc(a / b)};
        case Op::Mod:
            return {1.f, -std::floor(a / b)};
        case Op::Round:
        case Op::RoundEven:
        case Op::Ceil:
        case Op::Floor:
        case Op::Sign:
            return {};
        case Op::Fract:
        case Op::WgslFract:
            return {1.f};
        case Op::Mix:
            return {1.f - c, c, b - a};
        case Op::Clamp:
            if (std::fmax(a, b) > c)
            {
                return {0.f, 0.f, 1.f};
            }
            return a < b ? std::array<float, 4>{0.f, 1.f} : std::array<float, 4>{1.f};
        case Op::Select:
            return a < b ? std::array<float, 4>{0.f, 0.f, 1.f}
                         : std::array<float, 4>{0.f, 0.f, 0.f, 1.f};
        case Op::Sample:
            break;
        }
        throw std::logic_error("Unknown CPU evaluator derivative");
    }
}
