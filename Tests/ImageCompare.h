#pragma once

#include <juce_graphics/juce_graphics.h>

#include <cstdio>

// 共享像素比较 helper：逐像素严格相等、首个差异像素、失败消息均与历史实现一致。
// 失败计数通过引用传入，供各自测试文件既有的 failures 变量汇总。
namespace OpenTune::TestSupport {

inline bool findFirstPixelDifference(const juce::Image& lhs, const juce::Image& rhs,
                                     juce::Point<int>& difference)
{
    const juce::Image::BitmapData lhsData(lhs, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData rhsData(rhs, juce::Image::BitmapData::readOnly);
    for (int y = 0; y < lhs.getHeight(); ++y)
    {
        for (int x = 0; x < lhs.getWidth(); ++x)
        {
            if (lhsData.getPixelColour(x, y) != rhsData.getPixelColour(x, y))
            {
                difference = {x, y};
                return true;
            }
        }
    }
    return false;
}

inline bool samePixels(const juce::Image& lhs, const juce::Image& rhs)
{
    juce::Point<int> difference;
    return !findFirstPixelDifference(lhs, rhs, difference);
}

inline bool sameFrameSize(const juce::Image& lhs, const juce::Image& rhs, const char* label,
                          int& failures)
{
    if (lhs.getWidth() == rhs.getWidth() && lhs.getHeight() == rhs.getHeight())
        return true;
    std::fprintf(stderr, "FAIL: %s size mismatch %dx%d vs %dx%d\n", label,
                 lhs.getWidth(), lhs.getHeight(), rhs.getWidth(), rhs.getHeight());
    ++failures;
    return false;
}

inline bool expectSamePixels(const juce::Image& lhs, const juce::Image& rhs, const char* label,
                             int& failures)
{
    if (!sameFrameSize(lhs, rhs, label, failures))
        return false;
    juce::Point<int> difference;
    if (!findFirstPixelDifference(lhs, rhs, difference))
    {
        std::printf("%s: pixel-identical %dx%d\n", label, lhs.getWidth(), lhs.getHeight());
        return true;
    }
    const juce::Image::BitmapData lhsData(lhs, juce::Image::BitmapData::readOnly);
    const juce::Image::BitmapData rhsData(rhs, juce::Image::BitmapData::readOnly);
    std::fprintf(stderr, "FAIL: %s first differing pixel (%d,%d): %08x vs %08x\n", label,
                 difference.x, difference.y,
                 lhsData.getPixelColour(difference.x, difference.y).getARGB(),
                 rhsData.getPixelColour(difference.x, difference.y).getARGB());
    ++failures;
    return false;
}

inline bool expectDifferentPixels(const juce::Image& lhs, const juce::Image& rhs,
                                  const char* label, int& failures)
{
    if (!sameFrameSize(lhs, rhs, label, failures))
        return false;
    juce::Point<int> difference;
    if (!findFirstPixelDifference(lhs, rhs, difference))
    {
        std::fprintf(stderr, "FAIL: %s frames are pixel-identical\n", label);
        ++failures;
        return false;
    }
    std::printf("%s: frames differ, first differing pixel (%d,%d)\n", label,
                difference.x, difference.y);
    return true;
}

} // namespace OpenTune::TestSupport
