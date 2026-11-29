using Alfred.UI.Models;
using Alfred.UI.Services;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Navigation;
using Windows.System;

namespace Alfred.UI.Pages;

public sealed partial class ConversationsPage : Page
{
    private AlfredApiClient? _api;
    private List<ConversationThread> _allConversations = [];
    private const int PageSize = 50;
    private int _queryGeneration;
    private int _nextOffset;
    private bool _pageLoading;
    private bool _hasMore;
    private bool _failedAppend;
    private DispatcherTimer? _searchTimer;

    public UiPreferences Prefs => UiPreferences.Instance;

    public ConversationsPage()
    {
        InitializeComponent();
    }

    protected override async void OnNavigatedTo(NavigationEventArgs e)
    {
        base.OnNavigatedTo(e);
        if (e.Parameter is AlfredApiClient api)
            _api = api;
        _searchTimer?.Stop();
        await LoadConversations();
    }

    // ========================================================================
    // Carga de datos
    // ========================================================================

    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        _searchTimer?.Stop();
        _queryGeneration++;
        _pageLoading = false;
        base.OnNavigatedFrom(e);
    }

    private Task LoadConversations() => LoadPageAsync(append: false);

    private async Task LoadPageAsync(bool append)
    {
        if (_api == null || (append && (_pageLoading || !_hasMore && !_failedAppend))) return;
        int generation = append ? _queryGeneration : ++_queryGeneration;
        string query = SearchBox.Text.Trim();
        int offset = append ? _nextOffset : 0;
        _pageLoading = true;
        _failedAppend = false;
        LoadMoreButton.IsEnabled = false;
        RetryButton.Visibility = Visibility.Collapsed;
        PageStatusText.Text = append ? "Cargando más conversaciones..." : "Cargando conversaciones...";
        if (!append)
        {
            _allConversations = [];
            _nextOffset = 0;
            _hasMore = false;
            ConversationListView.ItemsSource = null;
            EmptyPanel.Visibility = Visibility.Collapsed;
            CountText.Text = "";
            LoadMoreButton.Visibility = Visibility.Collapsed;
        }
        List<ConversationThread>? page;
        try { page = await _api.GetConversationsPageAsync(PageSize, offset, query); }
        catch { page = null; }
        if (generation != _queryGeneration || query != SearchBox.Text.Trim()) return;
        _pageLoading = false;
        if (page == null)
        {
            _failedAppend = append;
            PageStatusText.Text = append
                ? "No se pudieron cargar más conversaciones. Las anteriores siguen disponibles."
                : "No se pudieron cargar las conversaciones. Comprueba la conexión y reintenta.";
            RetryButton.Visibility = Visibility.Visible;
            LoadMoreButton.Visibility = Visibility.Collapsed;
            EmptyPanel.Visibility = Visibility.Collapsed;
            return;
        }
        _nextOffset = offset + page.Count;
        _hasMore = page.Count == PageSize;
        var seen = _allConversations.Select(c => c.Id).ToHashSet();
        foreach (var item in page)
            if (seen.Add(item.Id)) _allConversations.Add(item);
        ApplyFilter();
        PageStatusText.Text = "";
        LoadMoreButton.IsEnabled = true;
        LoadMoreButton.Visibility = _hasMore ? Visibility.Visible : Visibility.Collapsed;
    }

    private void ApplyFilter()
    {
        // Se fijan primero solo entre las páginas cargadas; el offset mantiene
        // siempre el orden original devuelto por el servidor.
        var selected = ConversationListView.SelectionMode == ListViewSelectionMode.Multiple
            ? ConversationListView.SelectedItems.OfType<ConversationThread>().Select(c => c.Id).ToHashSet()
            : null;
        var visible = _allConversations.OrderByDescending(c => Prefs.IsPinned(c.Id)).ToList();
        ConversationListView.ItemsSource = visible;
        if (selected is { Count: > 0 })
            foreach (var item in visible.Where(c => selected.Contains(c.Id)))
                ConversationListView.SelectedItems.Add(item);
        EmptyPanel.Visibility = visible.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        bool searching = !string.IsNullOrWhiteSpace(SearchBox.Text);
        EmptyTitle.Text = searching ? "No hay coincidencias" : "No hay conversaciones";
        EmptyDescription.Text = searching ? "Prueba otra búsqueda o limpia el filtro." : "Crea una nueva conversación para comenzar.";
        CountText.Text = $"{visible.Count} cargadas";
    }

    private async void OnLoadMore(object sender, RoutedEventArgs e) => await LoadPageAsync(append: true);
    private async void OnRetryLoad(object sender, RoutedEventArgs e) => await LoadPageAsync(_failedAppend);

    // ========================================================================
    // Búsqueda del servidor, con espera breve para no consultar por tecla.
    // ========================================================================
    private void OnSearchTextChanged(object sender, TextChangedEventArgs e)
    {
        ClearSearchButton.Visibility = string.IsNullOrEmpty(SearchBox.Text)
            ? Visibility.Collapsed : Visibility.Visible;
        _queryGeneration++;
        _pageLoading = false;
        _hasMore = false;
        _failedAppend = false;
        _allConversations = [];
        _nextOffset = 0;
        ConversationListView.ItemsSource = null;
        CountText.Text = "";
        LoadMoreButton.Visibility = Visibility.Collapsed;
        RetryButton.Visibility = Visibility.Collapsed;
        EmptyPanel.Visibility = Visibility.Collapsed;
        PageStatusText.Text = "Esperando búsqueda...";
        _searchTimer ??= new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(300) };
        _searchTimer.Tick -= OnSearchTimerTick;
        _searchTimer.Tick += OnSearchTimerTick;
        _searchTimer.Stop();
        _searchTimer.Start();
    }

    private async void OnSearchTimerTick(object? sender, object e)
    {
        _searchTimer?.Stop();
        await LoadConversations();
    }

    private void OnSearchKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key == VirtualKey.Escape)
        {
            SearchBox.Text = "";
            e.Handled = true;
        }
    }

    private void OnClearSearch(object sender, RoutedEventArgs e)
    {
        SearchBox.Text = "";
    }

    // ========================================================================
    // Acciones
    // ========================================================================

    private void OnOpenConversation(object sender, RoutedEventArgs e)
    {
        if (sender is Button btn && btn.Tag is string id)
        {
            Frame.Navigate(typeof(ChatPage), _api);
            if (Frame.Content is ChatPage chatPage)
            {
                _ = chatPage.LoadConversationAsync(id);
            }
        }
    }

    private async void OnRenameConversation(object sender, RoutedEventArgs e)
    {
        if (_api == null || sender is not Button btn || btn.Tag is not ConversationThread conv) return;
        var input = new TextBox { Text = conv.Title, PlaceholderText = "Nuevo título", Header = "Título" };
        var error = new TextBlock { TextWrapping = TextWrapping.Wrap, Visibility = Visibility.Collapsed };
        var content = new StackPanel { Spacing = 8 };
        content.Children.Add(input);
        content.Children.Add(error);
        var dialog = new ContentDialog
        {
            Title = "Renombrar conversación", Content = content,
            PrimaryButtonText = "Guardar", CloseButtonText = "Cancelar", XamlRoot = XamlRoot
        };
        while (IsLoaded && await dialog.ShowAsync() == ContentDialogResult.Primary)
        {
            string title = input.Text.Trim();
            if (title == conv.Title) { btn.Focus(FocusState.Programmatic); return; }
            if (string.IsNullOrEmpty(title))
            {
                error.Text = "Escribe un título para guardar.";
                error.Visibility = Visibility.Visible;
                continue;
            }
            bool saved;
            try { saved = await _api.UpdateConversationTitleAsync(conv.Id, title); }
            catch { saved = false; }
            if (!IsLoaded) return;
            if (!saved)
            {
                error.Text = "No se pudo guardar. Comprueba la conexión y vuelve a intentarlo.";
                error.Visibility = Visibility.Visible;
                continue;
            }
            await LoadConversations();
            SearchBox.Focus(FocusState.Programmatic);
            return;
        }
        if (btn.IsLoaded) btn.Focus(FocusState.Programmatic);
    }

    private async void OnDeleteConversation(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;
        if (sender is not Button btn || btn.Tag is not string id) return;

        var conv = _allConversations.FirstOrDefault(c => c.Id == id);
        string title = conv?.Title ?? "esta conversacion";

        var dialog = new ContentDialog
        {
            Title = "Eliminar conversacion",
            Content = $"Se eliminara \"{title}\" y todos sus mensajes.\nEsta accion no se puede deshacer.",
            PrimaryButtonText = "Eliminar",
            CloseButtonText = "Cancelar",
            XamlRoot = this.XamlRoot
        };

        var result = await dialog.ShowAsync();
        if (result != ContentDialogResult.Primary) btn.Focus(FocusState.Programmatic);
        if (result == ContentDialogResult.Primary)
        {
            if (!await _api.DeleteConversationAsync(id))
            {
                NotificationService.Instance.ShowWarning("Alfred no pudo confirmar la eliminación. Comprueba la conexión y vuelve a intentarlo.");
                if (btn.IsLoaded) btn.Focus(FocusState.Programmatic);
                return;
            }
            if (!IsLoaded) return;
            await LoadConversations();
            SearchBox.Focus(FocusState.Programmatic);
        }
    }

    private void OnTogglePin(object sender, RoutedEventArgs e)
    {
        if (sender is not Button btn || btn.Tag is not string id) return;
        Prefs.TogglePinned(id);
        ApplyFilter();   // reordenar
    }

    private async void OnExportConversation(object sender, RoutedEventArgs e)
    {
        if (_api == null || sender is not Button btn || btn.Tag is not string id) return;
        try
        {
            var detail = await _api.GetConversationAsync(id);
            if (detail == null)
            {
                NotificationService.Instance.ShowError("No se pudo leer la conversación. Comprueba la conexión y vuelve a intentarlo.", "Exportar");
                return;
            }
            if (detail.Messages.Count == 0)
            {
                NotificationService.Instance.ShowWarning("La conversación no tiene mensajes para exportar.", "Exportar");
                return;
            }
            string markdown = ConversationExporter.ToMarkdown(detail);
            var picker = new Windows.Storage.Pickers.FileSavePicker
            {
                SuggestedStartLocation = Windows.Storage.Pickers.PickerLocationId.DocumentsLibrary,
                SuggestedFileName = ConversationExporter.SuggestFileName(detail.Title),
            };
            picker.FileTypeChoices.Add("Markdown", new List<string> { ".md" });
            if (App.CurrentWindow is null) return;
            var hwnd = WinRT.Interop.WindowNative.GetWindowHandle(App.CurrentWindow);
            WinRT.Interop.InitializeWithWindow.Initialize(picker, hwnd);
            var file = await picker.PickSaveFileAsync();
            if (file == null) return;
            await Windows.Storage.FileIO.WriteTextAsync(file, markdown);
            NotificationService.Instance.ShowSuccess($"Conversación exportada a {file.Name}.", "Exportar");
        }
        catch
        {
            NotificationService.Instance.ShowError("No se pudo exportar el archivo. Comprueba el destino y vuelve a intentarlo.", "Exportar");
        }
        finally { if (btn.IsLoaded) btn.Focus(FocusState.Programmatic); }
    }

    // ========================================================================
    // Seleccion multiple + eliminacion en lote
    // ========================================================================

    private void OnEnterSelectMode(object sender, RoutedEventArgs e)
    {
        ConversationListView.SelectionMode = ListViewSelectionMode.Multiple;
        ConversationListView.SelectionChanged += OnSelectionCountChanged;
        DeleteSelectedButton.Visibility = Visibility.Visible;
        DeleteSelectedButton.IsEnabled  = false;
        DeleteSelectedLabel.Text        = "Eliminar seleccionadas";
    }

    private void OnExitSelectMode(object sender, RoutedEventArgs e)
    {
        ConversationListView.SelectionChanged -= OnSelectionCountChanged;
        ConversationListView.SelectedItems.Clear();
        ConversationListView.SelectionMode = ListViewSelectionMode.None;
        DeleteSelectedButton.Visibility = Visibility.Collapsed;
        DeleteSelectedButton.IsEnabled  = false;
    }

    private void OnSelectionCountChanged(object sender, SelectionChangedEventArgs e)
    {
        int n = ConversationListView.SelectedItems.Count;
        DeleteSelectedLabel.Text  = n > 0 ? $"Eliminar seleccionadas ({n})" : "Eliminar seleccionadas";
        DeleteSelectedButton.IsEnabled = n > 0;
    }

    private async void OnDeleteSelected(object sender, RoutedEventArgs e)
    {
        if (_api == null) return;

        var selected = ConversationListView.SelectedItems
            .OfType<ConversationThread>()
            .ToList();
        if (selected.Count == 0) return;

        string preview = selected.Count <= 3
            ? string.Join("\n", selected.Select(c => $"• {c.Title}"))
            : string.Join("\n", selected.Take(3).Select(c => $"• {c.Title}"))
              + $"\n• ... y {selected.Count - 3} mas";

        var dialog = new ContentDialog
        {
            Title             = $"Eliminar {selected.Count} conversaciones",
            Content           = $"Se eliminaran las siguientes conversaciones y todos sus mensajes. "
                              + "Esta accion no se puede deshacer.\n\n" + preview,
            PrimaryButtonText = "Eliminar",
            CloseButtonText   = "Cancelar",
            DefaultButton     = ContentDialogButton.Close,
            XamlRoot          = this.XamlRoot
        };

        var result = await dialog.ShowAsync();
        if (result != ContentDialogResult.Primary)
        {
            DeleteSelectedButton.Focus(FocusState.Programmatic);
            return;
        }

        DeleteSelectedButton.IsEnabled = false;

        var ids = selected.Select(c => c.Id).ToList();
        var bulkResult = await _api.DeleteConversationsBulkAsync(ids);
        int ok = bulkResult.Deleted;
        int fail = Math.Max(0, bulkResult.Requested - ok);

        SelectModeToggle.IsChecked = false;   // dispara OnExitSelectMode -> limpia estado
        await LoadConversations();
        SearchBox.Focus(FocusState.Programmatic);

        if (fail == 0)
            NotificationService.Instance.ShowSuccess(
                $"{ok} conversaciones eliminadas correctamente.");
        else
            NotificationService.Instance.ShowWarning(
                $"{ok} eliminadas, {fail} con error. Reintenta en unos segundos.");
    }
}
