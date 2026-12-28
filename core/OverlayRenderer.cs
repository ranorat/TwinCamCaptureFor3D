using System;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Shapes;

namespace TwinCamCaptureFor3D;

public static class OverlayRenderer
{
    public static int NormalizeAngle(int angle)
        => angle is 0 or 90 or 180 or 270 ? angle : 0;

    public static double ComputeFitScale(double containerW, double containerH, int srcW, int srcH, int angle)
    {
        angle = NormalizeAngle(angle);
        if (containerW <= 1 || containerH <= 1 || srcW <= 0 || srcH <= 0)
            return 1.0;

        double baseScale = Math.Min(containerW / srcW, containerH / srcH);
        double baseW = srcW * baseScale;
        double baseH = srcH * baseScale;

        if (angle == 90 || angle == 270)
        {
            return Math.Min(containerW / Math.Max(1.0, baseH), containerH / Math.Max(1.0, baseW));
        }

        return 1.0;
    }

    public static Rect ComputeDisplayedVideoRect(double containerW, double containerH, int srcW, int srcH, int angle)
    {
        angle = NormalizeAngle(angle);
        if (containerW <= 1 || containerH <= 1)
            return Rect.Empty;

        if (srcW <= 1 || srcH <= 1)
            return new Rect(0, 0, containerW, containerH);

        double baseScale = Math.Min(containerW / srcW, containerH / srcH);
        double baseW = srcW * baseScale;
        double baseH = srcH * baseScale;

        if (angle == 90 || angle == 270)
        {
            double rotScale = Math.Min(containerW / Math.Max(1.0, baseH), containerH / Math.Max(1.0, baseW));
            double fw = baseH * rotScale;
            double fh = baseW * rotScale;
            return new Rect((containerW - fw) / 2.0, (containerH - fh) / 2.0, fw, fh);
        }

        return new Rect((containerW - baseW) / 2.0, (containerH - baseH) / 2.0, baseW, baseH);
    }

    public static void ApplyRotationTransform(
        Grid? container,
        Image? image,
        RotateTransform? rotate,
        ScaleTransform? scale,
        int srcW,
        int srcH,
        int angle)
    {
        if (container == null || image == null || rotate == null || scale == null) return;

        angle = NormalizeAngle(angle);
        rotate.Angle = angle;

        double cw = container.ActualWidth;
        double ch = container.ActualHeight;
        if (cw <= 1 || ch <= 1)
        {
            scale.ScaleX = 1.0;
            scale.ScaleY = 1.0;
            return;
        }

        double fitScale = ComputeFitScale(
            cw,
            ch,
            srcW > 0 ? srcW : (int)cw,
            srcH > 0 ? srcH : (int)ch,
            angle);

        image.LayoutTransform = Transform.Identity;
        scale.ScaleX = fitScale;
        scale.ScaleY = fitScale;
    }

    public static void RedrawOverlay(
        Canvas? canvas,
        double containerW,
        double containerH,
        int srcW,
        int srcH,
        int angle,
        bool showGrid5x5,
        bool showCenterDot)
    {
        if (canvas == null) return;
        canvas.Children.Clear();

        Rect rect = ComputeDisplayedVideoRect(containerW, containerH, srcW, srcH, angle);
        if (rect.IsEmpty || rect.Width <= 1 || rect.Height <= 1) return;

        canvas.Margin = new Thickness(rect.Left, rect.Top, 0, 0);
        canvas.Width = rect.Width;
        canvas.Height = rect.Height;

        if (showGrid5x5)
        {
            var gridBrush = new SolidColorBrush(Color.FromArgb(130, 0, 255, 180));
            gridBrush.Freeze();

            for (int i = 1; i < 5; i++)
            {
                double x = rect.Width * i / 5.0;
                double y = rect.Height * i / 5.0;
                canvas.Children.Add(new Line
                {
                    X1 = x, Y1 = 0, X2 = x, Y2 = rect.Height,
                    Stroke = gridBrush, StrokeThickness = 1, SnapsToDevicePixels = true
                });
                canvas.Children.Add(new Line
                {
                    X1 = 0, Y1 = y, X2 = rect.Width, Y2 = y,
                    Stroke = gridBrush, StrokeThickness = 1, SnapsToDevicePixels = true
                });
            }
        }

        if (showCenterDot)
        {
            double cx = rect.Width / 2.0;
            double cy = rect.Height / 2.0;

            var crossBrush = new SolidColorBrush(Color.FromArgb(220, 255, 60, 60));
            crossBrush.Freeze();

            const double arm = 18.0;
            const double gap = 4.0;

            canvas.Children.Add(new Line { X1 = cx - arm, Y1 = cy, X2 = cx - gap, Y2 = cy, Stroke = crossBrush, StrokeThickness = 1.5, SnapsToDevicePixels = true });
            canvas.Children.Add(new Line { X1 = cx + gap, Y1 = cy, X2 = cx + arm, Y2 = cy, Stroke = crossBrush, StrokeThickness = 1.5, SnapsToDevicePixels = true });
            canvas.Children.Add(new Line { X1 = cx, Y1 = cy - arm, X2 = cx, Y2 = cy - gap, Stroke = crossBrush, StrokeThickness = 1.5, SnapsToDevicePixels = true });
            canvas.Children.Add(new Line { X1 = cx, Y1 = cy + gap, X2 = cx, Y2 = cy + arm, Stroke = crossBrush, StrokeThickness = 1.5, SnapsToDevicePixels = true });

            var dot = new Ellipse { Width = 8, Height = 8, Fill = crossBrush };
            Canvas.SetLeft(dot, cx - 4);
            Canvas.SetTop(dot, cy - 4);
            canvas.Children.Add(dot);
        }
    }
}