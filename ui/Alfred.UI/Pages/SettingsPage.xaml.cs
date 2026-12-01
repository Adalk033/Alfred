using Alfred.UI.Services;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Automation;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Media.Imaging;
using Microsoft.UI.Xaml.Navigation;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Runtime.InteropServices.WindowsRuntime;
using Windows.Storage;
using Windows.Storage.Pickers;

namespace Alfred.UI.Pages;

public sealed partial class SettingsPage : Page
{
    private AlfredApiClient? _api;
    private bool _isLoadingEncryption;
    private bool _encryptionBusy;
    private bool _lastEncryptionEnabled;
    private bool _encryptionCanChange;

    public UiPreferences Prefs => UiPreferences.Instance;

    public SettingsPage()
    {
        _suppressPreferenceEvents = true;
        InitializeComponent();
        _suppressPreferenceEvents = false;
    }

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        base.OnNavigatedTo(e);
        if (e.Parameter is AlfredApiClient api)
            _api = api;
        LoadUiPreferences();
        await LoadEncryptionStatus();
        await LoadAllSettings();
    }

    // ========================================================================
    // Preferencias generales y de apariencia
    // ========================================================================

    private bool _suppressPreferenceEvents;

    private void LoadUiPreferences()
    {
        var prefs = Prefs;
        _suppressPreferenceEvents = true;
        try
        {
            SendShortcutCombo.SelectedIndex = prefs.SendWithCtrlEnter ? 1 : 0;

            // Tema
            for (int i = 0; i < ThemeCombo.Items.Count; i++)
            {
                if (ThemeCombo.Items[i] is ComboBoxItem item
                    && item.Tag?.ToString() == prefs.Theme.ToString())
                {
                    ThemeCombo.SelectedIndex = i;
                    break;
                }
            }

            // Densidad
            for (int i = 0; i < DensityCombo.Items.Count; i++)
            {
                if (DensityCombo.Items[i] is ComboBoxItem item
                    && item.Tag?.ToString() == prefs.Density.ToString())
                {
                    DensityCombo.SelectedIndex = i;
                    break;
                }
            }

            // Tamaño fuente
            FontSizeSlider.Value = prefs.FontSize;
            FontSizeLabel.Text = $"{(int)prefs.FontSize} px";

            // Animaciones
            AnimationsToggle.IsOn = prefs.Animations;

            // Swatches de acento
            BuildAccentSwatches();
        }
        finally
        {
            _suppressPreferenceEvents = false;
        }
    }

    private void OnSendShortcutChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressPreferenceEvents || SendShortcutCombo.SelectedIndex < 0) return;
        Prefs.SetSendWithCtrlEnter(SendShortcutCombo.SelectedIndex == 1);
    }

    private void BuildAccentSwatches()
    {
        var items = new List<FrameworkElement>();
        foreach (var (name, hex) in UiPreferences.AccentPalette)
        {
            var color = UiPreferences.TryParseHex(hex) ?? Microsoft.UI.Colors.Indigo;
            bool isSelected = string.Equals(hex, UiPreferences.Instance.AccentHex, StringComparison.OrdinalIgnoreCase);

            var swatch = new RadioButton
            {
                GroupName = "AccentColors",
                IsChecked = isSelected,
                MinWidth = 0,
                Padding = new Thickness(0),
                Content = new Border
                {
                    Width = 22,
                    Height = 22,
                    CornerRadius = new CornerRadius(11),
                    Background = new Microsoft.UI.Xaml.Media.SolidColorBrush(color),
                    BorderThickness = new Thickness(1),
                    BorderBrush = ThemedBrushes.Get("AlfredSwatchBorder", Microsoft.UI.Colors.White, this)
                }
            };
            ToolTipService.SetToolTip(swatch, name);
            AutomationProperties.SetName(swatch, name);
            swatch.Checked += (_, _) => UiPreferences.Instance.SetAccent(hex);
            items.Add(swatch);
        }
        AccentSwatches.ItemsSource = items;
    }

    private void OnThemeChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressPreferenceEvents) return;
        if (ThemeCombo.SelectedItem is ComboBoxItem item
            && Enum.TryParse<AppTheme>(item.Tag?.ToString() ?? "System", out var t))
        {
            UiPreferences.Instance.SetTheme(t);
        }
    }

    private void OnDensityChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_suppressPreferenceEvents) return;
        if (DensityCombo.SelectedItem is ComboBoxItem item
            && Enum.TryParse<UiDensity>(item.Tag?.ToString() ?? "Comfortable", out var d))
        {
            UiPreferences.Instance.SetDensity(d);
        }
    }

    private void OnFontSizeChanged(object sender, Microsoft.UI.Xaml.Controls.Primitives.RangeBaseValueChangedEventArgs e)
    {
        if (_suppressPreferenceEvents) return;
        UiPreferences.Instance.SetFontSize(e.NewValue);
        FontSizeLabel.Text = $"{(int)e.NewValue} px";
    }

    private void OnAnimationsToggled(object sender, RoutedEventArgs e)
    {
        if (_suppressPreferenceEvents) return;
        UiPreferences.Instance.SetAnimations(AnimationsToggle.IsOn);
    }

    // ========================================================================
    // Carga de configuracion
    // ========================================================================

    private async Task LoadAllSettings()
    {
        if (_api == null) return;

        // Cargar perfil de usuario
        var settings = await _api.GetUserSettingsAsync();
        UserNameBox.Text = settings.GetValueOrDefault("user_name", "");
        UserAgeBox.Text = settings.GetValueOrDefault("user_age", "");
        UserOccupationBox.Text = settings.GetValueOrDefault("user_occupation", "");
        AboutUserBox.Text = settings.GetValueOrDefault("about_user", "");

        // Cargar foto de perfil
        string profilePic = settings.GetValueOrDefault("profile_picture", "");
        await LoadProfilePicture(profilePic);
        if (!string.IsNullOrEmpty(settings.GetValueOrDefault("user_name", "")))
            ProfilePicture.DisplayName = settings.GetValueOrDefault("user_name", "?");

        // Cargar personalizacion
        AssistantNameBox.Text = settings.GetValueOrDefault("assistant_name", "Alfred");
        CustomInstructionsBox.Text = settings.GetValueOrDefault("custom_instructions", "");
        ResponseLanguageBox.Text = settings.GetValueOrDefault("response_language", "auto");

        // Tono de respuesta
        string tone = settings.GetValueOrDefault("response_tone", "professional");
        for (int i = 0; i < ToneCombo.Items.Count; i++)
        {
            if (ToneCombo.Items[i] is ComboBoxItem item && item.Tag?.ToString() == tone)
            {
                ToneCombo.SelectedIndex = i;
                break;
            }
        }

        // Cargar info GPU
        var gpu = await _api.GetGpuReportAsync();
        if (gpu != null)
        {
            GpuStatusText.Text = gpu.HasCuda
                ? $"CUDA disponible\n{gpu.Report}"
                : $"Sin CUDA\n{gpu.Report}";
        }
        else
        {
            GpuStatusText.Text = "No se pudo obtener info de GPU";
        }

    }

    private async Task LoadEncryptionStatus()
    {
        if (_api == null || _encryptionBusy) return;
        _encryptionBusy = true;
        SetEncryptionControlsBusy(true);
        try { await RefreshEncryptionStatusAsync(); }
        finally
        {
            _encryptionBusy = false;
            SetEncryptionControlsBusy(false);
        }
    }

    private async Task<bool> RefreshEncryptionStatusAsync()
    {
        var status = await _api!.GetEncryptionStatusAsync();
        if (status == null)
        {
            EncryptionStatusText.Text = "No se pudo comprobar el estado del cifrado. Comprueba la conexión y vuelve a intentarlo.";
            EncryptionKeyText.Text = "El estado de protección no está confirmado.";
            _encryptionCanChange = false;
            return false;
        }

        _lastEncryptionEnabled = status.Enabled;
        _isLoadingEncryption = true;
        EncryptionToggle.IsOn = status.Enabled;
        _isLoadingEncryption = false;
        _encryptionCanChange = status.Supported == true && (status.Status is "ready" or "disabled");
        EncryptionStatusText.Text = status.Status switch
        {
            "ready" => "Cifrado activado y clave disponible.",
            "disabled" => "Cifrado desactivado para registros nuevos.",
            "missing_key" => "Protección configurada, pero falta la clave. El cifrado no está disponible.",
            "invalid_key" => "Protección configurada, pero la clave no es válida. El cifrado no está disponible.",
            "unsupported" => "El cifrado no es compatible con esta instalación.",
            _ => "No se pudo confirmar el estado del cifrado."
        };
        EncryptionKeyText.Text = status.Status is "missing_key" or "invalid_key"
            ? "Para recuperar el acceso, cierra Alfred, restaura el archivo original de clave en %APPDATA%\\Alfred\\data\\secret.key sin sobrescribir la copia original y reinicia Alfred. Después comprueba el estado de nuevo."
            : "";
        return true;
    }

    private void SetEncryptionControlsBusy(bool busy)
    {
        RetryEncryptionButton.IsEnabled = !busy;
        EncryptionToggle.IsEnabled = !busy && _encryptionCanChange;
    }

    private async void OnRetryEncryptionStatus(object sender, RoutedEventArgs e)
    {
        await LoadEncryptionStatus();
    }

    // ========================================================================
    // Guardar perfil
    // ========================================================================

    private async void OnSaveProfile(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;

        if (sender is Button btn)
            btn.IsEnabled = false;

        try
        {
            await SaveSettingsAsync(_api, "Perfil guardado", [
                ("user_name", UserNameBox.Text, "nombre"),
                ("user_age", UserAgeBox.Text, "edad"),
                ("user_occupation", UserOccupationBox.Text, "ocupación"),
                ("about_user", AboutUserBox.Text, "acerca de ti")
            ]);
        }
        catch (Exception ex)
        {
            await ShowDialog("Error", $"No se pudo guardar: {ex.Message}");
        }
        finally
        {
            if (sender is Button b)
                b.IsEnabled = true;
        }
    }

    // ========================================================================
    // Foto de perfil
    // ========================================================================

    private async void OnChangeProfilePicture(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;

        var picker = new FileOpenPicker();
        picker.SuggestedStartLocation = PickerLocationId.PicturesLibrary;
        picker.FileTypeFilter.Add(".jpg");
        picker.FileTypeFilter.Add(".jpeg");
        picker.FileTypeFilter.Add(".png");
        picker.FileTypeFilter.Add(".bmp");

        // WinUI 3 requiere HWND
        var hwnd = WinRT.Interop.WindowNative.GetWindowHandle(App.CurrentWindow);
        WinRT.Interop.InitializeWithWindow.Initialize(picker, hwnd);

        StorageFile? file = await picker.PickSingleFileAsync();
        if (file == null) return;

        try
        {
            var props = await file.GetBasicPropertiesAsync();
            if (props.Size > 5 * 1024 * 1024) // 5 MB
            {
                NotificationService.Instance.ShowWarning("La imagen no debe superar 5 MB.");
                return;
            }

            byte[] bytes = await ReadFileBytes(file);
            string base64 = Convert.ToBase64String(bytes);

            if (!await _api.SetUserSettingAsync("profile_picture", base64))
            {
                NotificationService.Instance.ShowWarning("Alfred no pudo confirmar el cambio de foto. Vuelve a intentarlo.");
                return;
            }
            await LoadProfilePicture(base64);

            NotificationService.Instance.ShowSuccess("Foto de perfil actualizada.");
        }
        catch (Exception ex)
        {
            NotificationService.Instance.ShowError($"Error al cambiar foto: {ex.Message}");
        }
    }

    private async void OnRemoveProfilePicture(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;

        try
        {
            if (!await _api.DeleteUserSettingAsync("profile_picture"))
            {
                NotificationService.Instance.ShowWarning("Alfred no pudo confirmar que se quitó la foto. Vuelve a intentarlo.");
                return;
            }
            ProfilePicture.ProfilePicture = null;
            RemovePictureButton.Visibility = Visibility.Collapsed;

            NotificationService.Instance.ShowInfo("Foto de perfil eliminada.");
        }
        catch (Exception ex)
        {
            NotificationService.Instance.ShowError($"Error al quitar foto: {ex.Message}");
        }
    }

    private async Task LoadProfilePicture(string base64)
    {
        if (string.IsNullOrEmpty(base64))
        {
            ProfilePicture.ProfilePicture = null;
            RemovePictureButton.Visibility = Visibility.Collapsed;
            return;
        }

        try
        {
            byte[] bytes = Convert.FromBase64String(base64);
            var stream = new Windows.Storage.Streams.InMemoryRandomAccessStream();
            await stream.WriteAsync(bytes.AsBuffer());
            stream.Seek(0);

            var bitmapImage = new BitmapImage();
            await bitmapImage.SetSourceAsync(stream);
            ProfilePicture.ProfilePicture = bitmapImage;
            RemovePictureButton.Visibility = Visibility.Visible;
        }
        catch
        {
            ProfilePicture.ProfilePicture = null;
            RemovePictureButton.Visibility = Visibility.Collapsed;
        }
    }

    private static async Task<byte[]> ReadFileBytes(StorageFile file)
    {
        using var stream = await file.OpenStreamForReadAsync();
        using var ms = new MemoryStream();
        await stream.CopyToAsync(ms);
        return ms.ToArray();
    }

    // ========================================================================
    // Guardar personalizacion
    // ========================================================================

    private async void OnSavePersonalization(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;

        if (sender is Button btn)
            btn.IsEnabled = false;

        try
        {
            string assistantName = string.IsNullOrWhiteSpace(AssistantNameBox.Text) ? "Alfred" : AssistantNameBox.Text;
            var settings = new List<(string Key, string Value, string Label)>
            {
                ("assistant_name", assistantName, "nombre del asistente"),
                ("custom_instructions", CustomInstructionsBox.Text, "instrucciones"),
                ("response_language", string.IsNullOrWhiteSpace(ResponseLanguageBox.Text) ? "auto" : ResponseLanguageBox.Text.Trim(), "idioma de respuesta")
            };
            if (ToneCombo.SelectedItem is ComboBoxItem toneItem)
                settings.Add(("response_tone", toneItem.Tag?.ToString() ?? "professional", "tono"));

            await SaveSettingsAsync(_api, "Personalización guardada", settings);
        }
        catch (Exception ex)
        {
            await ShowDialog("Error", $"No se pudo guardar: {ex.Message}");
        }
        finally
        {
            if (sender is Button b)
                b.IsEnabled = true;
        }
    }

    // ========================================================================
    // Cifrado
    // ========================================================================

    private async void OnEncryptionToggled(object sender, RoutedEventArgs e)
    {
        if (_api == null || _isLoadingEncryption || _encryptionBusy) return;
        bool desired = EncryptionToggle.IsOn;
        bool previous = _lastEncryptionEnabled;
        _encryptionBusy = true;
        SetEncryptionControlsBusy(true);
        EncryptionStatusText.Text = desired ? "Activación de cifrado pendiente..." : "Desactivación de cifrado pendiente...";
        try
        {
            bool success = await _api.SetupEncryptionAsync(desired);
            if (!success)
            {
                _isLoadingEncryption = true;
                EncryptionToggle.IsOn = previous;
                _isLoadingEncryption = false;
                bool verified = await RefreshEncryptionStatusAsync();
                await ShowDialog("No se pudo cambiar el cifrado", verified
                    ? "El cambio no fue confirmado. Revisa el estado y la clave mostrados y vuelve a intentarlo."
                    : "No se pudo contactar con el servicio o confirmar el cambio. Comprueba la conexión y vuelve a consultar el estado.");
            }
            else if (!await RefreshEncryptionStatusAsync())
            {
                await ShowDialog("Estado sin confirmar", "El servicio aceptó el cambio, pero no se pudo verificar. Comprueba de nuevo antes de confiar en el cifrado.");
            }
        }
        catch
        {
            _isLoadingEncryption = true;
            EncryptionToggle.IsOn = previous;
            _isLoadingEncryption = false;
            EncryptionStatusText.Text = "No se pudo confirmar el cambio ni el estado de protección.";
            EncryptionKeyText.Text = "Comprueba la conexión y consulta de nuevo el estado.";
            _encryptionCanChange = false;
        }
        finally
        {
            _encryptionBusy = false;
            SetEncryptionControlsBusy(false);
        }
    }

    // ========================================================================
    // Helpers
    // ========================================================================

    private async Task SaveSettingsAsync(AlfredApiClient api, string successTitle,
        IReadOnlyList<(string Key, string Value, string Label)> settings)
    {
        var unconfirmed = new List<string>();
        foreach (var (key, value, label) in settings)
        {
            string trimmed = value.Trim();
            bool saved = trimmed.Length == 0
                ? await api.DeleteUserSettingAsync(key) : await api.SetUserSettingAsync(key, trimmed);
            if (!saved) unconfirmed.Add(label);
        }
        if (unconfirmed.Count == 0)
            await ShowDialog(successTitle, "Alfred confirmó el guardado de todos los cambios.");
        else
            await ShowDialog("Guardado sin confirmar",
                $"Alfred no pudo confirmar estos campos ({string.Join(", ", unconfirmed)}). Tus valores siguen en pantalla. Puedes volver a guardar.");
    }

    private async void OnExportDiagnostic(object sender, RoutedEventArgs e)
    {
        if (_api == null || sender is not Button button) return;
        button.IsEnabled = false;
        try
        {
            var report = await _api.GetDiagnosticReportAsync();
            if (!IsLoaded || XamlRoot == null) return;

            var model = report["backend"]?["model"] as JsonObject;
            var modelName = model?["name"]?.DeepClone();
            model?.Remove("name");
            var format = new JsonSerializerOptions(JsonSerializerOptions.Default) { WriteIndented = true };
            var preview = new TextBox
            {
                Header = "Vista previa del archivo", IsReadOnly = true, AcceptsReturn = true,
                TextWrapping = TextWrapping.Wrap, MaxHeight = 340, Text = report.ToJsonString(format)
            };
            var content = new StackPanel { Spacing = 8 };
            if (report["backend"] == null)
                content.Children.Add(new TextBlock
                {
                    Text = "El backend no respondió. El informe contiene los datos disponibles del escritorio.",
                    TextWrapping = TextWrapping.Wrap
                });
            if (model != null && modelName != null)
            {
                var includeName = new CheckBox { Content = "Incluir nombre del modelo" };
                includeName.Checked += (_, _) =>
                {
                    model["name"] = modelName.DeepClone();
                    preview.Text = report.ToJsonString(format);
                };
                includeName.Unchecked += (_, _) =>
                {
                    model.Remove("name");
                    preview.Text = report.ToJsonString(format);
                };
                content.Children.Add(includeName);
            }
            content.Children.Add(preview);
            var dialog = new ContentDialog
            {
                Title = "Diagnóstico de Alfred", Content = content, XamlRoot = XamlRoot,
                PrimaryButtonText = "Guardar archivo", CloseButtonText = "Cerrar", DefaultButton = ContentDialogButton.Close
            };
            if (await dialog.ShowAsync() != ContentDialogResult.Primary || App.CurrentWindow is not { } window) return;

            var picker = new FileSavePicker { SuggestedFileName = "alfred-diagnostico" };
            picker.FileTypeChoices.Add("JSON", [".json"]);
            WinRT.Interop.InitializeWithWindow.Initialize(picker, WinRT.Interop.WindowNative.GetWindowHandle(window));
            var file = await picker.PickSaveFileAsync();
            if (file == null) return;
            await FileIO.WriteTextAsync(file, preview.Text);
            NotificationService.Instance.ShowSuccess("Diagnóstico guardado.");
        }
        catch
        {
            NotificationService.Instance.ShowError("No se pudo guardar el diagnóstico. Vuelve a intentarlo.");
        }
        finally
        {
            button.IsEnabled = true;
            if (button.IsLoaded) button.Focus(FocusState.Programmatic);
        }
    }

    private async Task ShowDialog(string title, string content)
    {
        var dialog = new ContentDialog
        {
            Title = title,
            Content = content,
            CloseButtonText = "Aceptar",
            XamlRoot = this.XamlRoot
        };
        await dialog.ShowAsync();
    }
}
