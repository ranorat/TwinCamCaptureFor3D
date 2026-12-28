using System;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using System.Windows;

namespace TwinCamCaptureFor3D;

public partial class App : Application
{
    private const string EmbeddedDllResourceName = "SimpleCaptureGui.Resources.CaptureBridge.dll";

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern bool SetDllDirectory(string lpPathName);

    protected override void OnStartup(StartupEventArgs e)
    {
        EnsureNativeDllAvailable();
        base.OnStartup(e);
    }

    private static void EnsureNativeDllAvailable()
    {
        Assembly asm = Assembly.GetExecutingAssembly();
        using Stream? resStream = asm.GetManifestResourceStream(EmbeddedDllResourceName);
        if (resStream == null)
        {
            return;
        }

        using var ms = new MemoryStream();
        resStream.CopyTo(ms);
        byte[] dllBytes = ms.ToArray();

        string hashHex = Convert.ToHexString(SHA256.HashData(dllBytes))[..12];
        string nativeDir = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),
            "SimpleCaptureGui",
            $"native_{hashHex}");

        Directory.CreateDirectory(nativeDir);
        string dllPath = Path.Combine(nativeDir, "CaptureBridge.dll");

        bool needsWrite = true;
        if (File.Exists(dllPath))
        {
            var fi = new FileInfo(dllPath);
            if (fi.Length == dllBytes.Length)
            {
                needsWrite = false;
            }
        }

        if (needsWrite)
        {
            File.WriteAllBytes(dllPath, dllBytes);
        }

        SetDllDirectory(nativeDir);
    }
}