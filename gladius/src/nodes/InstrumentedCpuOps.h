#pragma once

#include "InstrumentedCpuVisitor.h"

namespace gladius::nodes
{
    enum class InstrumentedCpuVisitor::Op
    {
        Constant,
        Copy,
        Add,
        Subtract,
        Multiply,
        Divide,
        Min,
        Max,
        Abs,
        Sqrt,
        BoxExteriorLength,
        Pow,
        Sin,
        Cos,
        Tan,
        Asin,
        Acos,
        Atan,
        Atan2,
        Sinh,
        Cosh,
        Tanh,
        Exp,
        Log,
        Log2,
        Log10,
        Fmod,
        WgslFmod,
        Mod,
        Round,
        RoundEven,
        Ceil,
        Floor,
        Sign,
        Fract,
        WgslFract,
        Mix,
        Clamp,
        Select,
        Sample
    };
}
