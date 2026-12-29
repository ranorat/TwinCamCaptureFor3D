using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Threading;
using Microsoft.Win32;
using static TwinCamCaptureFor3D.CaptureBridgeNative;

namespace TwinCamCaptureFor3D;

public partial class MainWindow : Window
{
    private readonly CaptureSession[] _sessions = [new(0), new(1)];
    private readonly DispatcherTimer _pollTimer = new() { Interval = TimeSpan.FromMilliseconds(15) };

    private volatile bool _isPreviewOff;
    private volatile bool _swapEyes;
    private bool _isUpdatingDeviceSelection;
    private int _lastLeftAudioIndex = -1;
    private int _lastRightAudioIndex = -1;

    private CaptureSession LeftSession => _sessions[0];
    private CaptureSession RightSession => _sessions[1];
    private bool IsAnyPreviewRunning => LeftSession.IsPreviewRunning || RightSession.IsPreviewRunning;
    private bool IsAnyRecording => LeftSession.IsRecording || RightSession.IsRecording;

    public MainWindow()
    {
        InitializeComponent();
        ApplyWindowTitleWithVersion("Twin");
        PopulateAvailableEncoders(LeftEncoderEngineCombo);
        PopulateAvailableEncoders(RightEncoderEngineCombo);

        _pollTimer.Tick += OnPollTimerTick;
        Loaded += (_, _) => LoadDevices();
        Closing += (_, _) => CleanupAll();

        OutputFolderTextBox.Text = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.MyVideos),
            "TwinCamCaptureFor3D");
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

        var videoDevices = DeviceCatalog.GetVideoDevices();
        var audioDevices = DeviceCatalog.GetAudioDevices(includeNone: true);

        _isUpdatingDeviceSelection = true;
        try
        {
            PopulateDeviceCombos(LeftVideoDeviceCombo, LeftAudioDeviceCombo, videoDevices, audioDevices, 0);
            PopulateDeviceCombos(RightVideoDeviceCombo, RightAudioDeviceCombo, videoDevices, audioDevices, videoDevices.Count > 1 ? 1 : 0);

            EnsureDistinctVideoSelection(driverIsLeft: true);
            PopulateFormats(LeftVideoDeviceCombo, LeftFormatCombo);
            PopulateFormats(RightVideoDeviceCombo, RightFormatCombo);

            SelectPairedAudioWithFallback(LeftVideoDeviceCombo, LeftAudioDeviceCombo, videoDevices, audioDevices);
            SelectPairedAudioWithFallback(RightVideoDeviceCombo, RightAudioDeviceCombo, videoDevices, audioDevices);
            ResolveAudioConflict(driverIsLeft: true, preferSwap: false);

            PopulateAudioFormats(LeftAudioDeviceCombo, LeftAudioFormatCombo);
            PopulateAudioFormats(RightAudioDeviceCombo, RightAudioFormatCombo);

            _lastLeftAudioIndex = GetSelectedAudioIndex(LeftAudioDeviceCombo);
            _lastRightAudioIndex = GetSelectedAudioIndex(RightAudioDeviceCombo);

            int leftVidIdx = LeftVideoDeviceCombo.SelectedItem is DeviceItem lv ? lv.Index : -1;
            int rightVidIdx = RightVideoDeviceCombo.SelectedItem is DeviceItem rv ? rv.Index : -1;
            int leftPaired = leftVidIdx >= 0 ? cb_find_paired_audio_device(leftVidIdx) : -1;
            int rightPaired = rightVidIdx >= 0 ? cb_find_paired_audio_device(rightVidIdx) : -1;

            string pairLog = $"[PairCheck] L({leftVidIdx})->{leftPaired}, R({rightVidIdx})->{rightPaired}";
            try
            {
                File.AppendAllText(
                    Path.Combine(AppContext.BaseDirectory, "capture_stats.log"),
                    $"{DateTime.Now:yyyy-MM-dd HH:mm:ss} {pairLog}{Environment.NewLine}");
            }
            catch { }

            int lIdx = GetSelectedAudioIndex(LeftAudioDeviceCombo);
            int rIdx = GetSelectedAudioIndex(RightAudioDeviceCombo);
            LeftStatusText.Text = $"Pair L:{leftPaired}(sel={lIdx}) R:{rightPaired}(sel={rIdx})";
        }
        finally
        {
            _isUpdatingDeviceSelection = false;
        }

        UpdateCameraSettingsButtonState();
    }

    private static void SelectPairedAudioWithFallback(
        ComboBox videoCombo,
        ComboBox audioCombo,
        List<DeviceItem> videoDevices,
        List<DeviceItem> audioDevices)
    {
        if (videoCombo.SelectedItem is not DeviceItem vid) return;
        int pairedAudIdx = DeviceCatalog.FindPairedAudioIndex(vid, videoDevices, audioDevices);
        if (pairedAudIdx >= 0 && SelectAudioByIndex(audioCombo, pairedAudIdx)) return;
        audioCombo.SelectedIndex = 0;
    }

    private static void PopulateDeviceCombos(
        ComboBox videoCombo, ComboBox audioCombo,
        List<DeviceItem> videoDevices, List<DeviceItem> audioDevices, int preferredVideoIdx)
    {
        videoCombo.Items.Clear();
        foreach (var v in videoDevices) videoCombo.Items.Add(v);
        if (videoCombo.Items.Count > 0)
            videoCombo.SelectedIndex = Math.Clamp(preferredVideoIdx, 0, videoCombo.Items.Count - 1);

        audioCombo.Items.Clear();
        foreach (var a in audioDevices) audioCombo.Items.Add(a);
        audioCombo.SelectedIndex = 0;
    }

    private void LeftVideoDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
        => OnVideoSelectionChanged(driverIsLeft: true);

    private void RightVideoDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
        => OnVideoSelectionChanged(driverIsLeft: false);

    private void OnVideoSelectionChanged(bool driverIsLeft)
    {
        if (_isUpdatingDeviceSelection) return;
        var videos = DeviceCatalog.GetVideoDevices();
        var audios = DeviceCatalog.GetAudioDevices(includeNone: true);

        _isUpdatingDeviceSelection = true;
        try
        {
            bool secondaryChanged = EnsureDistinctVideoSelection(driverIsLeft);
            PopulateFormats(LeftVideoDeviceCombo, LeftFormatCombo);
            PopulateFormats(RightVideoDeviceCombo, RightFormatCombo);

            if (driverIsLeft)
            {
                SelectPairedAudioWithFallback(LeftVideoDeviceCombo, LeftAudioDeviceCombo, videos, audios);
                if (secondaryChanged)
                    SelectPairedAudioWithFallback(RightVideoDeviceCombo, RightAudioDeviceCombo, videos, audios);
            }
            else
            {
                SelectPairedAudioWithFallback(RightVideoDeviceCombo, RightAudioDeviceCombo, videos, audios);
                if (secondaryChanged)
                    SelectPairedAudioWithFallback(LeftVideoDeviceCombo, LeftAudioDeviceCombo, videos, audios);
            }

            ResolveAudioConflict(driverIsLeft, preferSwap: false);
            PopulateAudioFormats(LeftAudioDeviceCombo, LeftAudioFormatCombo);
            PopulateAudioFormats(RightAudioDeviceCombo, RightAudioFormatCombo);

            _lastLeftAudioIndex = GetSelectedAudioIndex(LeftAudioDeviceCombo);
            _lastRightAudioIndex = GetSelectedAudioIndex(RightAudioDeviceCombo);
        }
        finally
        {
            _isUpdatingDeviceSelection = false;
        }
        UpdateCameraSettingsButtonState();
    }

    private bool EnsureDistinctVideoSelection(bool driverIsLeft)
    {
        ComboBox primary = driverIsLeft ? LeftVideoDeviceCombo : RightVideoDeviceCombo;
        ComboBox secondary = driverIsLeft ? RightVideoDeviceCombo : LeftVideoDeviceCombo;

        if (primary.SelectedItem is not DeviceItem pDev || secondary.SelectedItem is not DeviceItem sDev) return false;
        if (pDev.Index != sDev.Index || secondary.Items.Count <= 1) return false;

        for (int i = 0; i < secondary.Items.Count; i++)
        {
            if (secondary.Items[i] is DeviceItem candidate && candidate.Index != pDev.Index)
            {
                secondary.SelectedIndex = i;
                return true;
            }
        }
        return false;
    }

    private void ResolveAudioConflict(bool driverIsLeft, bool preferSwap)
    {
        ComboBox primary = driverIsLeft ? LeftAudioDeviceCombo : RightAudioDeviceCombo;
        ComboBox secondary = driverIsLeft ? RightAudioDeviceCombo : LeftAudioDeviceCombo;
        int prevPrimaryIdx = driverIsLeft ? _lastLeftAudioIndex : _lastRightAudioIndex;

        int pIdx = GetSelectedAudioIndex(primary);
        int sIdx = GetSelectedAudioIndex(secondary);
        if (pIdx < 0 || pIdx != sIdx) return;

        if (preferSwap && prevPrimaryIdx >= 0 && prevPrimaryIdx != pIdx && SelectAudioByIndex(secondary, prevPrimaryIdx))
            return;

        SelectAudioByIndex(secondary, -1);
    }

    private static int GetSelectedAudioIndex(ComboBox combo) => combo.SelectedItem is DeviceItem d ? d.Index : -1;

    private static bool SelectAudioByIndex(ComboBox combo, int targetIndex)
    {
        for (int i = 0; i < combo.Items.Count; i++)
        {
            if (combo.Items[i] is DeviceItem d && d.Index == targetIndex)
            {
                combo.SelectedIndex = i;
                return true;
            }
        }
        return false;
    }

    private void LeftAudioDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
        => OnAudioSelectionChanged(driverIsLeft: true);

    private void RightAudioDeviceCombo_SelectionChanged(object sender, SelectionChangedEventArgs e)
        => OnAudioSelectionChanged(driverIsLeft: false);

    private void OnAudioSelectionChanged(bool driverIsLeft)
    {
        if (_isUpdatingDeviceSelection) return;
        _isUpdatingDeviceSelection = true;
        try
        {
            ResolveAudioConflict(driverIsLeft, preferSwap: true);
            PopulateAudioFormats(LeftAudioDeviceCombo, LeftAudioFormatCombo);
            PopulateAudioFormats(RightAudioDeviceCombo, RightAudioFormatCombo);
            _lastLeftAudioIndex = GetSelectedAudioIndex(LeftAudioDeviceCombo);
            _lastRightAudioIndex = GetSelectedAudioIndex(RightAudioDeviceCombo);
        }
        finally
        {
            _isUpdatingDeviceSelection = false;
        }
    }

    private static void PopulateFormats(ComboBox videoCombo, ComboBox formatCombo)
    {
        formatCombo.Items.Clear();
        if (videoCombo.SelectedItem is not DeviceItem vid) return;
        foreach (var fmt in DeviceCatalog.GetVideoFormats(vid.Index))
            formatCombo.Items.Add(fmt);
        if (formatCombo.Items.Count > 0) formatCombo.SelectedIndex = 0;
    }

    private static void PopulateAudioFormats(ComboBox audioCombo, ComboBox audioFormatCombo)
    {
        audioFormatCombo.Items.Clear();
        if (audioCombo.SelectedItem is not DeviceItem aud || aud.Index < 0)
        {
            audioFormatCombo.IsEnabled = false;
            return;
        }
        audioFormatCombo.IsEnabled = true;
        foreach (var fmt in DeviceCatalog.GetAudioFormats(aud.Index, includeFallbackGrid: false))
            audioFormatCombo.Items.Add(fmt);
        if (audioFormatCombo.Items.Count > 0) audioFormatCombo.SelectedIndex = 0;
    }

    private void RefreshButton_Click(object sender, RoutedEventArgs e)
    {
        LoadDevices();
        LeftStatusText.Text = "デバイス一覧を更新しました。";
        RightStatusText.Text = "待機中";
    }

    private void StartPreviewButton_Click(object sender, RoutedEventArgs e)
    {
        if (LeftVideoDeviceCombo.SelectedItem is not DeviceItem leftVid) return;

        var leftFmt = LeftFormatCombo.SelectedItem is VideoFormatItem lItem
            ? lItem
            : new VideoFormatItem(1920, 1080, 30.0, 0, CB_FMT_UNKNOWN, "1920x1080 @ 30fps");

        StopPreviewInternal();

        var leftOpt = new CbStartOptions
        {
            deviceIndex = leftVid.Index,
            width = leftFmt.Width,
            height = leftFmt.Height,
            targetFps = leftFmt.Fps,
            preferredFormat = leftFmt.PixelFormat,
            preferredFourcc = leftFmt.Fourcc,
            retryCount = 1,
            retryDelayMs = 300
        };

        int hrLeft = LeftSession.StartPreview(leftOpt);
        if (hrLeft != 0)
        {
            LeftStatusText.Text = $"左プレビュー開始失敗: hr=0x{hrLeft:X8}";
            return;
        }

        bool rightStarted = false;
        string rightVidName = string.Empty;
        if (RightVideoDeviceCombo.SelectedItem is DeviceItem rv && rv.Index != leftVid.Index)
        {
            rightVidName = rv.Name;
            var rightFmt = RightFormatCombo.SelectedItem is VideoFormatItem rItem ? rItem : leftFmt;
            var rightOpt = new CbStartOptions
            {
                deviceIndex = rv.Index,
                width = rightFmt.Width,
                height = rightFmt.Height,
                targetFps = rightFmt.Fps,
                preferredFormat = rightFmt.PixelFormat,
                preferredFourcc = rightFmt.Fourcc,
                retryCount = 1,
                retryDelayMs = 300
            };

            int hrRight = RightSession.StartPreview(rightOpt);
            if (hrRight == 0)
            {
                rightStarted = true;
                RightStatusText.Text = $"プレビュー中: {rv.Name} ({rightFmt.Label})";
            }
            else
            {
                RightStatusText.Text = $"右プレビュー開始失敗: hr=0x{hrRight:X8}（左のみ稼働）";
            }
        }
        else
        {
            RightStatusText.Text = "待機中（右カメラ未選択または同一）";
        }

        bool bothStarted = rightStarted;
        _pollTimer.Start();

        StartPreviewButton.IsEnabled = false;
        StopPreviewButton.IsEnabled = true;
        StartRecordButton.IsEnabled = bothStarted;
        SaveImageButton.IsEnabled = bothStarted;

        LeftStatusText.Text = rightStarted
            ? $"同時プレビュー中: 左={leftVid.Name} / 右={rightVidName}"
            : $"プレビュー中: {leftVid.Name} ({leftFmt.Label})";
    }

    private void StopPreviewButton_Click(object sender, RoutedEventArgs e)
    {
        StopRecordingInternal();
        StopPreviewInternal();
        LeftStatusText.Text = "プレビュー停止";
        RightStatusText.Text = "プレビュー停止";
    }

    private void OnPollTimerTick(object? sender, EventArgs e)
    {
        if (!IsAnyPreviewRunning) return;

        var now = DateTime.UtcNow;
        var leftSnap = LeftSession.UpdateAndGetSnapshot(now);
        var rightSnap = RightSession.UpdateAndGetSnapshot(now);

        bool is4k = IsAnyRecording && leftSnap.HasStreamInfo && (leftSnap.StreamInfo.width >= 3840 || leftSnap.StreamInfo.height >= 2160);

        bool lCreated = false, rCreated = false;
        if (LeftSession.PollPreview(_isPreviewOff, is4k, out lCreated) || rCreated) { }
        if (RightSession.PollPreview(_isPreviewOff, is4k, out rCreated)) { }

        if (lCreated || rCreated)
        {
            ApplySwapTargetSources();
            UpdateAllRotations();
        }
        else if (!_isPreviewOff)
        {
            ApplySwapTargetSources();
        }

        string leftMsg = BuildStatusText("L", leftSnap);
        string rightMsg = BuildStatusText("R", rightSnap);

        if (_swapEyes)
        {
            LeftStatusText.Text = rightMsg;
            RightStatusText.Text = leftMsg;
        }
        else
        {
            LeftStatusText.Text = leftMsg;
            RightStatusText.Text = rightMsg;
        }
    }

    private static string BuildStatusText(string label, SessionSnapshot s)
    {
        string streamPart = s.HasStreamInfo
            ? $"{s.StreamInfo.width}x{s.StreamInfo.height} / Frames={s.StreamInfo.frameCount}{s.FpsSummary}"
            : "ストリーム未取得";

        if (!s.IsRecording)
            return $"プレビュー中[{label}]: {streamPart}";

        long lag = Math.Max(0L, s.TargetFrames - s.WrittenFrames);
        string dur = CaptureSession.FormatDuration(s.Elapsed);
        string errPart = string.IsNullOrEmpty(s.Error) ? string.Empty : $" ERR={s.Error}";
        return $"録画中[{label}] {dur} | Enc:{s.EncFps:0.0}fps W:{s.WrittenFrames} T:{s.TargetFrames} Lag:{lag} Dup:{s.DupFrames} Same:{s.SameFrames} | {streamPart}{errPart}";
    }

    private void StartRecordButton_Click(object sender, RoutedEventArgs e)
    {
        if (!LeftSession.IsPreviewRunning || !RightSession.IsPreviewRunning || IsAnyRecording) return;

        string dir = EnsureOutputDirectory();
        string stamp = $"{DateTime.Now:yyyyMMdd_HHmmss_fff}";

        var leftOpt = BuildRecordingOptions(
            slotIndex: 0,
            outputPath: Path.Combine(dir, $"twin_{stamp}_L.mp4"),
            audioCombo: LeftAudioDeviceCombo,
            audioFormatCombo: LeftAudioFormatCombo,
            audioBitrateCombo: LeftAudioBitrateCombo,
            engineCombo: LeftEncoderEngineCombo,
            qualityBox: LeftQualityTextBox);

        var rightOpt = BuildRecordingOptions(
            slotIndex: 1,
            outputPath: Path.Combine(dir, $"twin_{stamp}_R.mp4"),
            audioCombo: RightAudioDeviceCombo,
            audioFormatCombo: RightAudioFormatCombo,
            audioBitrateCombo: RightAudioBitrateCombo,
            engineCombo: RightEncoderEngineCombo,
            qualityBox: RightQualityTextBox);

        int hrL = LeftSession.StartRecording(leftOpt, out string errL);
        int hrR = RightSession.StartRecording(rightOpt, out string errR);

        if (hrL != 0 || hrR != 0)
        {
            StopRecordingInternal();
            LeftStatusText.Text = $"録画開始失敗 (L={errL} / R={errR})";
            return;
        }

        StartRecordButton.IsEnabled = false;
        StopRecordButton.IsEnabled = true;
        StartPreviewButton.IsEnabled = false;
        StopPreviewButton.IsEnabled = false;
        LeftStatusText.Text = $"同時録画中 ({stamp})";
    }

    private static RecordingStartOptions BuildRecordingOptions(
        int slotIndex,
        string outputPath,
        ComboBox audioCombo,
        ComboBox audioFormatCombo,
        ComboBox audioBitrateCombo,
        ComboBox engineCombo,
        TextBox qualityBox)
    {
        int audIdx = GetSelectedAudioIndex(audioCombo);
        var audFmt = audIdx >= 0 && audioFormatCombo.SelectedItem is AudioFormatItem af ? af : (AudioFormatItem?)null;
        int audioBitrateBps = audIdx >= 0 && audioBitrateCombo.SelectedItem is ComboBoxItem brItem
            && brItem.Tag is string brTag
            && int.TryParse(brTag, out int bps)
            ? bps
            : 0;
        var kind = engineCombo.SelectedItem is EncoderEngineItem item ? item.Kind : CbEncoderKind.Auto;
        int q = int.TryParse(qualityBox.Text.Trim(), out int parsed) ? Math.Clamp(parsed, 0, 100) : 85;
        return new RecordingStartOptions(
            OutputPath: outputPath,
            AudioDeviceIndex: audIdx,
            AudioFormat: audFmt,
            EncoderKind: kind,
            FixedQuality: q,
            PreferHardware: 1,
            AudioBitrateBps: audioBitrateBps);
    }

    private void StopRecordButton_Click(object sender, RoutedEventArgs e)
    {
        StopRecordingInternal();
        string summary = $"停止済: {LeftSession.FormatStopSummary()} / {RightSession.FormatStopSummary()}";
        LeftStatusText.Text = summary;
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
        foreach (var s in _sessions) s.StopRecording();
        StartRecordButton.IsEnabled = LeftSession.IsPreviewRunning && RightSession.IsPreviewRunning;
        StopRecordButton.IsEnabled = false;
        StartPreviewButton.IsEnabled = !IsAnyPreviewRunning;
        StopPreviewButton.IsEnabled = IsAnyPreviewRunning;
        LeftVideoDeviceCombo.IsEnabled = !IsAnyPreviewRunning;
        LeftFormatCombo.IsEnabled = !IsAnyPreviewRunning;
        RightVideoDeviceCombo.IsEnabled = !IsAnyPreviewRunning;
        RightFormatCombo.IsEnabled = !IsAnyPreviewRunning;
    }

    private void StopPreviewInternal()
    {
        _pollTimer.Stop();
        foreach (var s in _sessions) s.StopPreview();
        LeftPreviewImage.Source = null;
        RightPreviewImage.Source = null;

        StartPreviewButton.IsEnabled = true;
        StopPreviewButton.IsEnabled = false;
        StartRecordButton.IsEnabled = false;
        StopRecordButton.IsEnabled = false;
        SaveImageButton.IsEnabled = false;
        LeftVideoDeviceCombo.IsEnabled = true;
        LeftFormatCombo.IsEnabled = true;
        RightVideoDeviceCombo.IsEnabled = true;
        RightFormatCombo.IsEnabled = true;
    }

    private void CleanupAll()
    {
        foreach (var s in _sessions) s.Dispose();
        _pollTimer.Stop();
    }

    private void SaveImageButton_Click(object sender, RoutedEventArgs e)
    {
        if (!IsAnyPreviewRunning) return;
        string dir = EnsureOutputDirectory();
        string stamp = $"{DateTime.Now:yyyyMMdd_HHmmss_fff}";

        bool okL = LeftSession.TrySaveSnapshotPng(Path.Combine(dir, $"twin_{stamp}_L.png"), GetRotationAngle(LeftRotationCombo));
        bool okR = RightSession.TrySaveSnapshotPng(Path.Combine(dir, $"twin_{stamp}_R.png"), GetRotationAngle(RightRotationCombo));

        LeftStatusText.Text = (okL && okR) ? $"左右画像を保存しました ({stamp})"
            : (okL || okR) ? $"片側のみ保存されました (L={okL}, R={okR})"
            : "保存できるフレームがありません。";
    }

    private void SwapEyesCheckBox_Changed(object sender, RoutedEventArgs e)
    {
        _swapEyes = SwapEyesCheckBox.IsChecked == true;
        ApplySwapTargetSources();
        UpdateAllRotations();
    }

    private void ApplySwapTargetSources()
    {
        if (LeftPreviewImage == null || RightPreviewImage == null) return;
        LeftPreviewImage.Source = _swapEyes ? RightSession.PreviewBitmap : LeftSession.PreviewBitmap;
        RightPreviewImage.Source = _swapEyes ? LeftSession.PreviewBitmap : RightSession.PreviewBitmap;
    }

    private (System.Windows.Media.Imaging.WriteableBitmap? LeftBmp, System.Windows.Media.Imaging.WriteableBitmap? RightBmp, int LeftAngle, int RightAngle) GetEffectiveDisplayState()
    {
        int lAngle = GetRotationAngle(LeftRotationCombo);
        int rAngle = GetRotationAngle(RightRotationCombo);
        return _swapEyes
            ? (RightSession.PreviewBitmap, LeftSession.PreviewBitmap, rAngle, lAngle)
            : (LeftSession.PreviewBitmap, RightSession.PreviewBitmap, lAngle, rAngle);
    }

    private void UpdateAllRotations()
    {
        if (!IsLoaded) return;

        var (lBmp, rBmp, lAngle, rAngle) = GetEffectiveDisplayState();
        OverlayRenderer.ApplyRotationTransform(LeftPreviewContainer, LeftPreviewImage, LeftRotateTransform, LeftScaleTransform, lBmp?.PixelWidth ?? 0, lBmp?.PixelHeight ?? 0, lAngle);
        OverlayRenderer.ApplyRotationTransform(RightPreviewContainer, RightPreviewImage, RightRotateTransform, RightScaleTransform, rBmp?.PixelWidth ?? 0, rBmp?.PixelHeight ?? 0, rAngle);
        RedrawAllOverlays();
    }

    private void RedrawAllOverlays()
    {
        if (!IsLoaded) return;
        if (LeftPreviewContainer == null || RightPreviewContainer == null) return;

        var (lBmp, rBmp, lAngle, rAngle) = GetEffectiveDisplayState();
        bool grid = Grid5x5CheckBox?.IsChecked == true;
        bool dot = CenterDotCheckBox?.IsChecked == true;

        OverlayRenderer.RedrawOverlay(
            LeftOverlayCanvas,
            LeftPreviewContainer.ActualWidth,
            LeftPreviewContainer.ActualHeight,
            lBmp?.PixelWidth ?? 0,
            lBmp?.PixelHeight ?? 0,
            lAngle,
            grid,
            dot);

        OverlayRenderer.RedrawOverlay(
            RightOverlayCanvas,
            RightPreviewContainer.ActualWidth,
            RightPreviewContainer.ActualHeight,
            rBmp?.PixelWidth ?? 0,
            rBmp?.PixelHeight ?? 0,
            rAngle,
            grid,
            dot);
    }

    private void PreviewOffCheckBox_Changed(object sender, RoutedEventArgs e)
    {
        _isPreviewOff = PreviewOffCheckBox.IsChecked == true;
        if (_isPreviewOff)
        {
            LeftPreviewImage.Source = null;
            RightPreviewImage.Source = null;
        }
        else
        {
            ApplySwapTargetSources();
        }
    }

    private void OverlayOption_Changed(object sender, RoutedEventArgs e) => RedrawAllOverlays();
    private void RotationCombo_SelectionChanged(object sender, SelectionChangedEventArgs e) => UpdateAllRotations();
    private void PreviewContainer_SizeChanged(object sender, SizeChangedEventArgs e) => UpdateAllRotations();

    private void UpdateCameraSettingsButtonState()
    {
        int lIdx = LeftVideoDeviceCombo.SelectedItem is DeviceItem lv ? lv.Index : -1;
        int rIdx = RightVideoDeviceCombo.SelectedItem is DeviceItem rv ? rv.Index : -1;
        LeftCameraSettingsButton.IsEnabled = CameraSettingsWindow.HasAnySupportedControl(lIdx);
        RightCameraSettingsButton.IsEnabled = CameraSettingsWindow.HasAnySupportedControl(rIdx);
    }

    private void LeftCameraSettingsButton_Click(object sender, RoutedEventArgs e)
    {
        if (LeftVideoDeviceCombo.SelectedItem is not DeviceItem lv || !CameraSettingsWindow.HasAnySupportedControl(lv.Index)) return;
        new CameraSettingsWindow(lv.Index, lv.Name) { Owner = this }.ShowDialog();
        UpdateCameraSettingsButtonState();
    }

    private void RightCameraSettingsButton_Click(object sender, RoutedEventArgs e)
    {
        if (RightVideoDeviceCombo.SelectedItem is not DeviceItem rv || !CameraSettingsWindow.HasAnySupportedControl(rv.Index)) return;
        new CameraSettingsWindow(rv.Index, rv.Name) { Owner = this }.ShowDialog();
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

    private static void PopulateAvailableEncoders(ComboBox combo)
    {
        combo.Items.Clear();
        foreach (var enc in DeviceCatalog.GetAvailableEncoders()) combo.Items.Add(enc);
        if (combo.Items.Count > 0) combo.SelectedIndex = 0;
    }

    private static int GetRotationAngle(ComboBox? combo)
        => combo?.SelectedItem is ComboBoxItem item && item.Tag is string tag && int.TryParse(tag, out int a)
            ? OverlayRenderer.NormalizeAngle(a)
            : 0;

    private string EnsureOutputDirectory()
    {
        string dir = string.IsNullOrWhiteSpace(OutputFolderTextBox.Text)
            ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyVideos), "TwinCamCaptureFor3D")
            : OutputFolderTextBox.Text.Trim();
        Directory.CreateDirectory(dir);
        OutputFolderTextBox.Text = dir;
        return dir;
    }
}