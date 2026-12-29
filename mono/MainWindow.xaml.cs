using System;
using System.IO;
using System.Reflection;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Threading;
using Microsoft.Win32;
using static TwinCamCaptureFor3D.CaptureBridgeNative;

namespace TwinCamCaptureFor3D;

public partial class MainWindow : Window
{
    private readonly CaptureSession _session = new(slotIndex: 0);
    private readonly DispatcherTimer _pollTimer = new() { Interval = TimeSpan.FromMilliseconds(15) };
    private volatile bool _isPreviewOff;

    public MainWindow()
    {
        InitializeComponent();
        ApplyWindowTitleWithVersion("Mono");
        PopulateAvailableEncoders();
        _pollTimer.Tick += OnPollTimerTick;
        Loaded += (_, _) => LoadDevices();
        Closing += (_, _) => CleanupAll();
        OutputFolderTextBox.Text = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.MyVideos),
            "SimpleCaptureGui");
    }

    private void ApplyWindowTitleWithVersion(string? modeSuffix = null)
    {
        var asm = Assembly.GetExecutingAssembly();
        string versionText = "2.0.2";

        var infoAttr = asm.GetCustomAttribute<AssemblyInformationalVersionAttribute>();
        if (!string.IsNullOrWhiteSpace(infoAttr?.InformationalVersion))
        {
            string raw = infoAttr.InformationalVersion;
            int plusIdx = raw.IndexOf('+');
            versionText = plusIdx >= 0 ? raw[..plusIdx] : raw;
        }
        else if (asm.GetName().Version is { } v && (v.Major > 0 || v.Minor > 0 || v.Build > 0))
        {
            versionText = v.Revision > 0
                ? $"{v.Major}.{v.Minor}.{v.Build}.{v.Revision}"
                : $"{v.Major}.{v.Minor}.{v.Build}";
        }

        string suffix = string.IsNullOrWhiteSpace(modeSuffix) ? string.Empty : $" [{modeSuffix}]";
        Title = $"TwinCamCaptureFor3D{suffix} v{versionText}";
    }

    private void LicenseButton_Click(object sender, RoutedEventArgs e)
        => LicenseDialog.Show(this);

    private void LoadDevices()
    {
        StopRecordingInternal();
        StopPreviewInternal();

        var videos = DeviceCatalog.GetVideoDevices();
        VideoDeviceCombo.Items.Clear();
        foreach (var v in videos) VideoDeviceCombo.Items.Add(v);
        if (VideoDeviceCombo.Items.Count > 0) VideoDeviceCombo.SelectedIndex = 0;

        var audios = DeviceCatalog.GetAudioDevices(includeNone: true);
        AudioDeviceCombo.Items.Clear();
        foreach (var a in audios) AudioDeviceCombo.Items.Add(a);
        AudioDeviceCombo.SelectedIndex = 0;

        SelectPairedAudioIfAvailable();
        UpdateCameraSettingsButtonState();
    }

    private void SelectPairedAudioIfAvailable()
    {
        if (VideoDeviceCombo.SelectedItem is not DeviceItem vid) return;

        var videos = new System.Collections.Generic.List<DeviceItem>();
        foreach (var item in VideoDeviceCombo.Items)
            if (item is DeviceItem d) videos.Add(d);

        var audios = new System.Collections.Generic.List<DeviceItem>();
        foreach (var item in AudioDeviceCombo.Items)
            if (item is DeviceItem d) audios.Add(d);

        int pairedIdx = DeviceCatalog.FindPairedAudioIndex(vid, videos, audios);
        if (pairedIdx >= 0)
        {
            for (int i = 0; i < AudioDeviceCombo.Items.Count; i++)
            {
                if (AudioDeviceCombo.Items[i] is DeviceItem aud && aud.Index == pairedIdx)
                {
                    AudioDeviceCombo.SelectedIndex = i;
                    return;
                }
            }
        }
        AudioDeviceCombo.SelectedIndex = 0;
    }

    private void VideoDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        FormatCombo.Items.Clear();
        if (VideoDeviceCombo.SelectedItem is not DeviceItem vid) return;

        foreach (var fmt in DeviceCatalog.GetVideoFormats(vid.Index))
            FormatCombo.Items.Add(fmt);
        if (FormatCombo.Items.Count > 0) FormatCombo.SelectedIndex = 0;

        SelectPairedAudioIfAvailable();
        UpdateCameraSettingsButtonState();
    }

    private void AudioDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
    {
        AudioFormatCombo.Items.Clear();
        if (AudioDeviceCombo.SelectedItem is not DeviceItem aud || aud.Index < 0)
        {
            AudioFormatCombo.IsEnabled = false;
            return;
        }

        AudioFormatCombo.IsEnabled = true;
        foreach (var fmt in DeviceCatalog.GetAudioFormats(aud.Index, includeFallbackGrid: true))
            AudioFormatCombo.Items.Add(fmt);
        if (AudioFormatCombo.Items.Count > 0) AudioFormatCombo.SelectedIndex = 0;
    }

    private void RefreshButton_Click(object sender, RoutedEventArgs e)
    {
        LoadDevices();
        StatusText.Text = "デバイス一覧を更新しました。";
    }

    private void StartPreviewButton_Click(object sender, RoutedEventArgs e)
    {
        if (VideoDeviceCombo.SelectedItem is not DeviceItem vid) return;

        var fmt = FormatCombo.SelectedItem is VideoFormatItem item
            ? item
            : new VideoFormatItem(1920, 1080, 30.0, 0, CB_FMT_UNKNOWN, "1920x1080 @ 30fps");

        var opt = new CbStartOptions
        {
            deviceIndex = vid.Index,
            width = fmt.Width,
            height = fmt.Height,
            targetFps = fmt.Fps,
            preferredFormat = fmt.PixelFormat,
            preferredFourcc = fmt.Fourcc,
            retryCount = 1,
            retryDelayMs = 300
        };

        int hr = _session.StartPreview(opt);
        if (hr != 0)
        {
            StatusText.Text = $"プレビュー開始失敗: hr=0x{hr:X8}";
            return;
        }

        _pollTimer.Start();
        StartPreviewButton.IsEnabled = false;
        StopPreviewButton.IsEnabled = true;
        StartRecordButton.IsEnabled = true;
        SaveImageButton.IsEnabled = true;
        StatusText.Text = $"プレビュー中: {vid.Name} ({fmt.Label})";
    }

    private void StopPreviewButton_Click(object sender, RoutedEventArgs e)
    {
        StopRecordingInternal();
        StopPreviewInternal();
        StatusText.Text = "プレビュー停止";
    }

    private void OnPollTimerTick(object? sender, EventArgs e)
    {
        if (!_session.IsPreviewRunning) return;

        var snap = _session.UpdateAndGetSnapshot(DateTime.UtcNow);
        bool is4kRec = _session.IsRecording && snap.HasStreamInfo && (snap.StreamInfo.width >= 3840 || snap.StreamInfo.height >= 2160);

        if (_session.PollPreview(_isPreviewOff, is4kRec, out bool created))
        {
            PreviewImage.Source = _session.PreviewBitmap;
            if (created) UpdatePreviewRotation();
        }

        if (!snap.HasStreamInfo) return;

        if (!_session.IsRecording)
        {
            StatusText.Text = $"プレビュー中: {snap.StreamInfo.width}x{snap.StreamInfo.height} / Frames={snap.StreamInfo.frameCount}{snap.FpsSummary}";
        }
        else
        {
            long lag = Math.Max(0L, snap.TargetFrames - snap.WrittenFrames);
            string dur = CaptureSession.FormatDuration(snap.Elapsed);
            StatusText.Text =
                $"録画中 {dur}: {snap.StreamInfo.width}x{snap.StreamInfo.height}{snap.FpsSummary}" +
                $" | W:{snap.WrittenFrames}/{snap.TargetFrames} dP:{snap.DeltaPush} dO:{snap.DeltaPop} dDrop:{snap.DeltaDrop} Q:{snap.RingQueued} Dup:{snap.DupFrames} Same:{snap.SameFrames} Lag:{lag}";
        }
    }

    private void StartRecordButton_Click(object sender, RoutedEventArgs e)
    {
        if (!_session.IsPreviewRunning || _session.IsRecording) return;

        string dir = EnsureOutputDirectory();
        string outputPath = Path.Combine(dir, $"capture_{DateTime.Now:yyyyMMdd_HHmmss}.mp4");
        int audIdx = AudioDeviceCombo.SelectedItem is DeviceItem aud ? aud.Index : -1;
        var audFmt = audIdx >= 0 && AudioFormatCombo.SelectedItem is AudioFormatItem af ? af : (AudioFormatItem?)null;
        var encKind = EncoderEngineCombo.SelectedItem is EncoderEngineItem encItem ? encItem.Kind : CbEncoderKind.Auto;

        int audioBitrateBps = AudioBitrateCombo.SelectedItem is ComboBoxItem brItem
            && brItem.Tag is string brTag
            && int.TryParse(brTag, out int bps)
            ? bps
            : 0;

        var opt = new RecordingStartOptions(
            OutputPath: outputPath,
            AudioDeviceIndex: audIdx,
            AudioFormat: audFmt,
            EncoderKind: encKind,
            FixedQuality: GetQsvQuality(),
            PreferHardware: 1,
            AudioBitrateBps: audioBitrateBps);

        int hr = _session.StartRecording(opt, out string err);
        if (hr != 0)
        {
            StatusText.Text = err;
            return;
        }

        var snap = _session.UpdateAndGetSnapshot(DateTime.UtcNow);
        EncoderNameText.Text = string.IsNullOrEmpty(snap.EncoderName) ? string.Empty : $"Encoder: {snap.EncoderName}";

        StartRecordButton.IsEnabled = false;
        StopRecordButton.IsEnabled = true;
        SaveImageButton.IsEnabled = true;
        VideoDeviceCombo.IsEnabled = false;
        FormatCombo.IsEnabled = false;
        StatusText.Text = $"録画中: {Path.GetFileName(outputPath)}{snap.FpsSummary}";
    }

    private void StopRecordButton_Click(object sender, RoutedEventArgs e)
    {
        var snap = _session.UpdateAndGetSnapshot(DateTime.UtcNow);
        StopRecordingInternal();

        string summary = $"停止済: {_session.FormatStopSummary()}{snap.FpsSummary}";
        StatusText.Text = summary;
        try
        {
            File.AppendAllText(
                Path.Combine(AppContext.BaseDirectory, "capture_stats.log"),
                $"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {summary}{Environment.NewLine}");
        }
        catch { }
    }

    private void StopRecordingInternal()
    {
        _session.StopRecording();
        StartRecordButton.IsEnabled = _session.IsPreviewRunning;
        StopRecordButton.IsEnabled = false;
        VideoDeviceCombo.IsEnabled = !_session.IsPreviewRunning;
        FormatCombo.IsEnabled = !_session.IsPreviewRunning;
    }

    private void StopPreviewInternal()
    {
        _pollTimer.Stop();
        _session.StopPreview();
        PreviewImage.Source = null;

        StartPreviewButton.IsEnabled = true;
        StopPreviewButton.IsEnabled = false;
        StartRecordButton.IsEnabled = false;
        StopRecordButton.IsEnabled = false;
        VideoDeviceCombo.IsEnabled = true;
        FormatCombo.IsEnabled = true;
        SaveImageButton.IsEnabled = false;
    }

    private void CleanupAll()
    {
        _session.Dispose();
        _pollTimer.Stop();
    }

    private void SaveImageButton_Click(object sender, RoutedEventArgs e)
    {
        if (!_session.IsPreviewRunning) return;

        string dir = EnsureOutputDirectory();
        string filePath = Path.Combine(dir, $"capture_{DateTime.Now:yyyyMMdd_HHmmss_fff}.png");
        if (_session.TrySaveSnapshotPng(filePath, GetRotationAngle()))
            StatusText.Text = $"画像を保存しました: {filePath}";
        else
            StatusText.Text = "保存できるフレームがありません。";
    }

    private int GetRotationAngle()
        => RotationCombo?.SelectedItem is ComboBoxItem item && item.Tag is string tag && int.TryParse(tag, out int a)
            ? OverlayRenderer.NormalizeAngle(a)
            : 0;

    private void UpdatePreviewRotation()
    {
        int angle = GetRotationAngle();
        int srcW = _session.PreviewBitmap?.PixelWidth ?? 0;
        int srcH = _session.PreviewBitmap?.PixelHeight ?? 0;
        OverlayRenderer.ApplyRotationTransform(PreviewContainer, PreviewImage, PreviewRotateTransform, PreviewScaleTransform, srcW, srcH, angle);
        RedrawOverlayCanvas();
    }

    private void RotationCombo_SelectionChanged(object sender, SelectionChangedEventArgs e) => UpdatePreviewRotation();
    private void PreviewContainer_SizeChanged(object sender, SizeChangedEventArgs e) => UpdatePreviewRotation();
    private void OverlayOption_Changed(object sender, RoutedEventArgs e) => RedrawOverlayCanvas();

    private void PreviewOffCheckBox_Changed(object sender, RoutedEventArgs e)
    {
        _isPreviewOff = PreviewOffCheckBox.IsChecked == true;
        if (_isPreviewOff)
        {
            PreviewImage.Source = null;
            if (!_session.IsRecording && _session.IsPreviewRunning)
                StatusText.Text = "プレビューOFF（キャプチャ継続中）";
        }
    }

    private void RedrawOverlayCanvas()
    {
        if (PreviewContainer == null) return;
        OverlayRenderer.RedrawOverlay(
            OverlayCanvas,
            PreviewContainer.ActualWidth,
            PreviewContainer.ActualHeight,
            _session.PreviewBitmap?.PixelWidth ?? 0,
            _session.PreviewBitmap?.PixelHeight ?? 0,
            GetRotationAngle(),
            Grid5x5CheckBox?.IsChecked == true,
            CenterDotCheckBox?.IsChecked == true);
    }

    private void PopulateAvailableEncoders()
    {
        EncoderEngineCombo.Items.Clear();
        foreach (var enc in DeviceCatalog.GetAvailableEncoders())
            EncoderEngineCombo.Items.Add(enc);
        if (EncoderEngineCombo.Items.Count > 0) EncoderEngineCombo.SelectedIndex = 0;
    }

    private int GetQsvQuality()
        => int.TryParse(QsvQualityTextBox.Text.Trim(), out int q) ? Math.Clamp(q, 1, 100) : 85;

    private string EnsureOutputDirectory()
    {
        string dir = string.IsNullOrWhiteSpace(OutputFolderTextBox.Text)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyVideos), "SimpleCaptureGui")
            : OutputFolderTextBox.Text.Trim();
        Directory.CreateDirectory(dir);
        OutputFolderTextBox.Text = dir;
        return dir;
    }

    private int GetSelectedVideoDeviceIndex()
        => VideoDeviceCombo.SelectedItem is DeviceItem vid ? vid.Index : -1;

    private string GetSelectedVideoDeviceName()
        => VideoDeviceCombo.SelectedItem is DeviceItem vid ? vid.Name : (VideoDeviceCombo.Text ?? string.Empty);

    private void UpdateCameraSettingsButtonState()
        => CameraSettingsButton.IsEnabled = CameraSettingsWindow.HasAnySupportedControl(GetSelectedVideoDeviceIndex());

    private void CameraSettingsButton_Click(object sender, RoutedEventArgs e)
    {
        int idx = GetSelectedVideoDeviceIndex();
        if (idx < 0 || !CameraSettingsWindow.HasAnySupportedControl(idx))
        {
            CameraSettingsButton.IsEnabled = false;
            return;
        }
        new CameraSettingsWindow(idx, GetSelectedVideoDeviceName()) { Owner = this }.ShowDialog();
        UpdateCameraSettingsButtonState();
    }

    private void BrowseFolderButton_Click(object sender, RoutedEventArgs e)
    {
        var dlg = new OpenFolderDialog
        {
            Title = "保存フォルダを選択",
            InitialDirectory = Directory.Exists(OutputFolderTextBox.Text)
                ? OutputFolderTextBox.Text
                : Environment.GetFolderPath(Environment.SpecialFolder.MyVideos)
        };
        if (dlg.ShowDialog(this) == true) OutputFolderTextBox.Text = dlg.FolderName;
    }
}