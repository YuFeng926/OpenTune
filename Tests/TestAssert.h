#pragma once

#include <algorithm>
#include <cmath>
#include <cstdio>

// 共享浮点比较：显式绝对容差 + 可选相对容差。diff <= absTol 或
// diff <= relTol * max(|a|,|b|) 判定相等；默认相对容差为 0 表示只按绝对容差。
namespace OpenTune::TestSupport {

inline bool nearlyEqual(double actual, double expected, double absoluteTolerance,
                        double relativeTolerance = 0.0)
{
    const double difference = std::abs(actual - expected);
    if (difference <= absoluteTolerance)
        return true;
    if (relativeTolerance <= 0.0)
        return false;
    const double scale = std::max(std::abs(actual), std::abs(expected));
    return difference <= relativeTolerance * scale;
}

} // namespace OpenTune::TestSupport

// 共享断言累加器：与历史实现逐字一致（FAIL: %s 到 stderr，失败自增）。
// 每个测试文件各自链接成独立可执行，inline 变量在单个可执行内唯一。
inline int failures = 0;

inline bool check(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
    return condition;
}
