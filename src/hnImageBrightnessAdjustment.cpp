#include "hnImageBrightnessAdjustment.h"
#include <QtGlobal>
#include <cmath>

hnImageBrightnessAdjustment::hnImageBrightnessAdjustment(int brightness)
    : m_brightness(qBound(-100, brightness, 100)), m_values()
{
    // Gamma 指数随滑块平滑变化；保留黑白端点，避免固定偏移截断大片高光。
    double exponent = std::pow(2.0, -m_brightness / 100.0);
    for (int value = 0; value < 256; value++)
    {
        m_values[value] = static_cast<uchar>(qBound(0,
            qRound(255.0 * std::pow(value / 255.0, exponent)), 255));
    }
}

void hnImageBrightnessAdjustment::apply(QImage& image) const
{
    // 0 为完全不处理，保留原始格式和数据；所有其他值使用同一张查找表。
    if (image.isNull() || m_brightness == 0)
    {
        return;
    }
    int channels = 3;
    if (image.hasAlphaChannel())
    {
        image = image.convertToFormat(QImage::Format_RGBA8888);
        channels = 4;
    }
    else
    {
        image = image.convertToFormat(QImage::Format_RGB888);
    }
    // 只修改 RGB 分量，不处理透明度及行尾填充字节。
    for (int y = 0; y < image.height(); y++)
    {
        uchar* row = image.scanLine(y);
        for (int x = 0; x < image.width(); x++)
        {
            uchar* pixel = row + x * channels;
            pixel[0] = m_values[pixel[0]];
            pixel[1] = m_values[pixel[1]];
            pixel[2] = m_values[pixel[2]];
        }
    }
}
