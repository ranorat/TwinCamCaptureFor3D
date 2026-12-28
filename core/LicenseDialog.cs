using System;
using System.IO;
using System.Reflection;
using System.Text;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;

namespace TwinCamCaptureFor3D;

public static class LicenseDialog
{
    public static void Show(Window owner, string? titlePrefix = null)
    {
        string noticeText = BuildNoticeText();

        var textBox = new TextBox
        {
            Text = noticeText,
            IsReadOnly = true,
            TextWrapping = TextWrapping.Wrap,
            VerticalScrollBarVisibility = ScrollBarVisibility.Auto,
            HorizontalScrollBarVisibility = ScrollBarVisibility.Disabled,
            FontFamily = new FontFamily("Consolas"),
            FontSize = 12,
            Padding = new Thickness(12),
            BorderThickness = new Thickness(0)
        };

        var closeButton = new Button
        {
            Content = "閉じる",
            Width = 96,
            Height = 28,
            HorizontalAlignment = HorizontalAlignment.Right,
            Margin = new Thickness(0, 8, 12, 10),
            IsCancel = true
        };

        var grid = new Grid();
        grid.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        grid.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        Grid.SetRow(textBox, 0);
        Grid.SetRow(closeButton, 1);
        grid.Children.Add(textBox);
        grid.Children.Add(closeButton);

        string prefix = string.IsNullOrWhiteSpace(titlePrefix) ? owner.Title : titlePrefix;
        var dialog = new Window
        {
            Title = $"{prefix} - ライセンス",
            Width = 740,
            Height = 540,
            WindowStartupLocation = WindowStartupLocation.CenterOwner,
            Owner = owner,
            Content = grid
        };
        closeButton.Click += (_, _) => dialog.Close();
        dialog.ShowDialog();
    }

    public static string BuildNoticeText()
    {
        var sb = new StringBuilder();

        string? thirdParty = TryReadEmbeddedText("THIRD_PARTY_NOTICES.txt");
        if (!string.IsNullOrWhiteSpace(thirdParty))
        {
            sb.AppendLine(thirdParty.TrimEnd());
        }
        else
        {
            sb.AppendLine("""
                TwinCamCaptureFor3D / CaptureBridge
                License: MIT License

                使用している主な基盤・ライブラリ:
                - .NET / WPF Runtime (Microsoft Corporation) - MIT License
                - Windows SDK / DirectShow / Media Foundation / WIC / DXGI / D3D11 / SetupAPI / CfgMgr32
                  (Microsoft Corporation) - Windows SDK / OS ライセンス条項に従う
                """);
        }

        string? appLicense = TryReadEmbeddedText("LICENSE");
        if (!string.IsNullOrWhiteSpace(appLicense))
        {
            sb.AppendLine();
            sb.AppendLine("============================================================");
            sb.AppendLine("Application LICENSE");
            sb.AppendLine("============================================================");
            sb.AppendLine(appLicense.TrimEnd());
        }

        return sb.ToString();
    }

    private static string? TryReadEmbeddedText(string fileSuffix)
    {
        Assembly[] assemblies =
        [
            Assembly.GetExecutingAssembly(),
            Assembly.GetEntryAssembly() ?? Assembly.GetExecutingAssembly()
        ];

        foreach (var asm in assemblies)
        {
            string? resourceName = Array.Find(
                asm.GetManifestResourceNames(),
                n => n.EndsWith(fileSuffix, StringComparison.OrdinalIgnoreCase));

            if (resourceName == null) continue;

            using var stream = asm.GetManifestResourceStream(resourceName);
            if (stream == null) continue;

            using var reader = new StreamReader(stream, Encoding.UTF8);
            return reader.ReadToEnd();
        }

        return null;
    }
}