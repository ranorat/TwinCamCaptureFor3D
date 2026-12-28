using System;
using System.Collections.ObjectModel;
using System.ComponentModel;
using System.Runtime.CompilerServices;
using System.Windows;
using System.Windows.Controls;

namespace TwinCamCaptureFor3D;

internal sealed class CameraControlItemViewModel : INotifyPropertyChanged
{
    private readonly int _deviceIndex;
    private readonly Action<string> _onStatus;
    private bool _suppressApply;
    private bool _isAuto;
    private int _currentVal;

    public CameraControlItemViewModel(
        int deviceIndex,
        CaptureBridgeNative.CbCameraControlSpec spec,
        string label,
        Action<string> onStatus)
    {
        _deviceIndex = deviceIndex;
        _onStatus = onStatus;

        Kind = (CaptureBridgeNative.CbControlKind)spec.Kind;
        PropertyId = spec.PropertyId;
        Label = label;
        IsSupported = spec.Supported != 0;
        AutoSupported = spec.AutoSupported != 0;
        MinVal = spec.MinVal;
        MaxVal = spec.MaxVal;
        StepVal = spec.StepVal > 0 ? spec.StepVal : 1;
        DefaultVal = spec.DefaultVal;

        _suppressApply = true;
        _isAuto = spec.IsAuto != 0;
        _currentVal = SnapToStep(spec.CurrentVal);
        _suppressApply = false;
    }

    public CaptureBridgeNative.CbControlKind Kind { get; }
    public int PropertyId { get; }
    public string Label { get; }
    public bool IsSupported { get; }
    public bool AutoSupported { get; }
    public int MinVal { get; }
    public int MaxVal { get; }
    public int StepVal { get; }
    public int DefaultVal { get; }

    public double RowOpacity => IsSupported ? 1.0 : 0.45;
    public bool IsAutoControlEnabled => IsSupported && AutoSupported;
    public bool IsManualValueEditable => IsSupported && !IsAuto;

    public bool IsSectionDividerAfter { get; internal set; }

    public string RangeSummary => IsSupported
        ? $"[{MinVal}..{MaxVal}] 刻:{StepVal} 既定:{DefaultVal}"
        : "非対応";

    public bool IsAuto
    {
        get => _isAuto;
        set
        {
            if (_isAuto == value) return;
            _isAuto = value;
            OnPropertyChanged();
            OnPropertyChanged(nameof(IsManualValueEditable));

            if (!_suppressApply)
            {
                ApplyToDevice();
            }
        }
    }

    public int CurrentVal
    {
        get => _currentVal;
        set
        {
            int snapped = SnapToStep(value);
            if (_currentVal == snapped) return;
            _currentVal = snapped;
            OnPropertyChanged();

            if (!_suppressApply)
            {
                ApplyToDevice();
            }
        }
    }

    public void SetValueFromDevice(int val, bool isAuto)
    {
        _suppressApply = true;
        _isAuto = isAuto;
        _currentVal = SnapToStep(val);
        OnPropertyChanged(nameof(IsAuto));
        OnPropertyChanged(nameof(CurrentVal));
        OnPropertyChanged(nameof(IsManualValueEditable));
        _suppressApply = false;
    }

    public void ResetToDefault()
    {
        if (!IsSupported) return;
        _suppressApply = true;
        _isAuto = false;
        _currentVal = SnapToStep(DefaultVal);
        OnPropertyChanged(nameof(IsAuto));
        OnPropertyChanged(nameof(CurrentVal));
        OnPropertyChanged(nameof(IsManualValueEditable));
        _suppressApply = false;

        ApplyToDevice();
    }

    private int SnapToStep(int raw)
    {
        int clamped = Math.Clamp(raw, MinVal, MaxVal);
        if (StepVal <= 1) return clamped;
        int offset = clamped - MinVal;
        int steps = (int)Math.Round((double)offset / StepVal);
        return Math.Clamp(MinVal + steps * StepVal, MinVal, MaxVal);
    }

    private void ApplyToDevice()
    {
        int hr = CaptureBridgeNative.cb_set_camera_control(
            _deviceIndex,
            (int)Kind,
            PropertyId,
            _currentVal,
            _isAuto ? 1 : 0);

        if (hr < 0)
        {
            _onStatus($"{Label} の反映に失敗しました (hr=0x{hr:X8})");
        }
        else
        {
            _onStatus($"{Label}: {(_isAuto ? "Auto" : _currentVal.ToString())}");
        }
    }

    public event PropertyChangedEventHandler? PropertyChanged;
    private void OnPropertyChanged([CallerMemberName] string? name = null)
        => PropertyChanged?.Invoke(this, new PropertyChangedEventArgs(name));
}

public partial class CameraSettingsWindow : Window
{
    private readonly int _deviceIndex;
    private readonly ObservableCollection<CameraControlItemViewModel> _items = new();

    public CameraSettingsWindow(int deviceIndex, string deviceDisplayName)
    {
        InitializeComponent();
        _deviceIndex = deviceIndex;
        DeviceHeaderText.Text = $"対象デバイス: {deviceDisplayName}";
        ControlsList.ItemsSource = _items;
        LoadControls();
    }

    public static bool HasAnySupportedControl(int deviceIndex)
    {
        if (deviceIndex < 0) return false;

        var specs = new CaptureBridgeNative.CbCameraControlSpec[17];
        int count = CaptureBridgeNative.cb_get_camera_controls(deviceIndex, specs, specs.Length);
        if (count <= 0) return false;

        for (int i = 0; i < count; i++)
        {
            if (specs[i].Supported != 0)
            {
                return true;
            }
        }
        return false;
    }

    private void LoadControls()
    {
        _items.Clear();
        var specs = new CaptureBridgeNative.CbCameraControlSpec[17];
        int count = CaptureBridgeNative.cb_get_camera_controls(_deviceIndex, specs, specs.Length);
        if (count <= 0)
        {
            StatusInfoText.Text = "コントロール情報を取得できませんでした（キャプチャ機器等は非対応の場合があります）。";
            return;
        }

        int supportedCount = 0;
        for (int i = 0; i < count; i++)
        {
            string label = ResolveLabel(specs[i].Kind, specs[i].PropertyId);
            var vm = new CameraControlItemViewModel(_deviceIndex, specs[i], label, msg => StatusInfoText.Text = msg);
            if (vm.IsSupported) supportedCount++;
            _items.Add(vm);
        }

        for (int i = 0; i < _items.Count - 1; i++)
        {
            if (_items[i].Kind == CaptureBridgeNative.CbControlKind.ProcAmp &&
                _items[i + 1].Kind == CaptureBridgeNative.CbControlKind.Camera)
            {
                _items[i].IsSectionDividerAfter = true;
            }
        }

        StatusInfoText.Text = $"{supportedCount} / {count} 項目が操作可能です（非対応項目はグレーアウト）。";
    }

    private static string ResolveLabel(int kind, int propId)
    {
        if (kind == (int)CaptureBridgeNative.CbControlKind.ProcAmp)
        {
            return propId switch
            {
                0 => "輝度 (Brightness)",
                1 => "コントラスト (Contrast)",
                2 => "色相 (Hue)",
                3 => "彩度 (Saturation)",
                4 => "シャープネス (Sharpness)",
                5 => "ガンマ (Gamma)",
                6 => "カラー有効 (ColorEnable)",
                7 => "ホワイトバランス",
                8 => "逆光補正 (Backlight)",
                9 => "ゲイン (Gain)",
                _ => $"ProcAmp #{propId}"
            };
        }

        return propId switch
        {
            0 => "パン (Pan)",
            1 => "チルト (Tilt)",
            2 => "ロール (Roll)",
            3 => "ズーム (Zoom)",
            4 => "露出 (Exposure)",
            5 => "アイリス (Iris)",
            6 => "ピント (Focus)",
            _ => $"Camera #{propId}"
        };
    }

    private void DefaultButton_Click(object sender, RoutedEventArgs e)
    {
        if (sender is Button btn && btn.Tag is CameraControlItemViewModel vm)
        {
            vm.ResetToDefault();
        }
    }

    private void ResetAllButton_Click(object sender, RoutedEventArgs e)
    {
        foreach (var vm in _items)
        {
            if (vm.IsSupported)
            {
                vm.ResetToDefault();
            }
        }
        StatusInfoText.Text = "対応項目の既定値を適用しました。";
    }

    private void ReloadButton_Click(object sender, RoutedEventArgs e)
    {
        LoadControls();
    }

    private void CloseButton_Click(object sender, RoutedEventArgs e)
    {
        Close();
    }
}