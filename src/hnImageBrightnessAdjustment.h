#pragma once

#include <QImage>

// 统一处理缩略图和高清瓦片的显示亮度，不修改原始图像文件。
class hnImageBrightnessAdjustment
{
public:
    explicit hnImageBrightnessAdjustment(int brightness);
    void apply(QImage& image) const;

private:
    int m_brightness;
    uchar m_values[256];
};
