using System.Collections.ObjectModel;
using Alfred.UI.Models;
using Alfred.UI.Services;
using Microsoft.UI;
using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;
using Microsoft.UI.Xaml.Documents;
using Microsoft.UI.Xaml.Input;
using Microsoft.UI.Xaml.Media;
using Microsoft.UI.Xaml.Media.Animation;
using Microsoft.UI.Xaml.Navigation;
using Windows.ApplicationModel.DataTransfer;
using Windows.Storage;
using Windows.Storage.Pickers;
using Windows.System;

namespace Alfred.UI.Pages;

public sealed partial class ChatPage : Page
{
    private const string AttachmentOnlyMessage = "[Mensaje con adjuntos sin texto]";

    private AlfredApiClient? _api;
    private bool _isSending;
    private bool _isComposingInput;
    private string? _conversationId;
    private long? _conversationRevision;
    private bool _historyRepresentable = true;
    private bool _operationBusy;
    private Task<bool>? _variantSyncTask;
    private int _viewGeneration;

    private CancellationTokenSource? _streamCts;
    private long _activeRequestId;
    private bool _stopRequested;
    private bool _stopRequestSent;
    private int _streamGeneration;

    // Autoscroll inteligente: solo seguir al fondo si el usuario ya esta
    // cerca del final (no arrastrarlo si subio a leer).
    private bool _stickToBottom = true;
    private const double AutoScrollThreshold = 48;

    // Serializa los ContentDialog: abrir un segundo mientras otro esta activo
    // lanza COMException en WinUI. Un unico timer reutilizado para las
    // notificaciones evita fugas de DispatcherTimer.
    private readonly SemaphoreSlim _dialogGate = new(1, 1);
    private DispatcherTimer? _notificationTimer;

    /// <summary>
    /// Muestra un ContentDialog garantizando que solo haya uno a la vez.
    /// </summary>
    private async Task<ContentDialogResult> ShowDialogSerializedAsync(ContentDialog dialog)
    {
        await _dialogGate.WaitAsync();
        int generation = _viewGeneration;
        var previousFocus = XamlRoot == null ? null : Microsoft.UI.Xaml.Input.FocusManager.GetFocusedElement(XamlRoot) as Control;
        try
        {
            return await dialog.ShowAsync();
        }
        finally
        {
            _dialogGate.Release();
            if (generation == _viewGeneration)
            {
                if (previousFocus?.IsLoaded == true) previousFocus.Focus(FocusState.Programmatic);
                else InputBox.Focus(FocusState.Programmatic);
            }
        }
    }

    private const int MaxAttachedFiles = 5;
    private readonly List<AttachedFileInfo> _attachedFiles = [];
    private bool _attachmentReadBusy;
    private const long MaxAttachedTextBytes = 40L * 1024 * 1024;
    private ChatTurn? _attachmentRecoveryTurn;
    private string? _attachmentRecoveryConversationId;
    private long? _attachmentRecoveryRevision;
    private string? _attachmentRecoveryQuestion;

    private static readonly string[] AllowedExtensions =
        [".txt", ".pdf", ".md", ".json", ".xml", ".csv", ".html", ".htm", ".log", ".yaml", ".yml", ".toml", ".ini", ".cfg", ".conf"];

    public ObservableCollection<string> Messages { get; } = [];

    // Arbol de conversacion. _root es el primer turno; cada variante apunta al
    // turno siguiente via NextTurn. El "active path" se obtiene siguiendo
    // turn.Active.NextTurn desde la raiz.
    private ChatTurn? _root;
    private LiveAssistantBubble? _liveBubble;
    private readonly List<RenderedTurn> _renderedTurns = [];
    private bool _searchRefreshPending;

    private static readonly string[] LoadingTips =
    [
        "Procesando tu consulta…",
        "Cargando contexto local…",
        "Generando tokens…",
        "Refinando la respuesta…",
        "Casi listo…",
    ];
    private DispatcherTimer? _loadingTipsTimer;
    private DateTime _loadingStarted;
    private int _loadingTipIndex;

    private DispatcherTimer? _variantResyncTimer;
    private ChatTurn? _pendingVariantResyncTurn;

    // Estado de busqueda local (Ctrl+F)
    private readonly List<SearchHit> _searchHits = [];
    private int _searchHitIndex = -1;

    public UiPreferences Prefs => UiPreferences.Instance;

    public ChatPage()
    {
        InitializeComponent();
        InputBox.TextCompositionStarted += (_, _) => _isComposingInput = true;
        InputBox.TextCompositionEnded += (_, _) => _isComposingInput = false;
        ApplyAnimationPreferences();

    }

    private void OnActualThemeChanged(FrameworkElement sender, object args)
    {
        DispatcherQueue.TryEnqueue(ForceRebuildAllBubbles);
    }

    protected override void OnNavigatedTo(NavigationEventArgs e)
    {
        base.OnNavigatedTo(e);
        if (e.Parameter is AlfredApiClient api)
            _api = api;

        ChatContext.ConversationId = _conversationId;
        ChatContext.Draft = InputBox.Text;
        ActualThemeChanged += OnActualThemeChanged;
        UiPreferences.Instance.Changed += OnUiPreferencesChanged;
        _ = RefreshModelAvailabilityAsync(_viewGeneration);
    }

    private async Task RefreshModelAvailabilityAsync(int generation)
    {
        if (_api == null) return;
        var status = await _api.GetModelStatusAsync();
        if (generation == _viewGeneration)
            UpdateModelAvailability(status?.ModelConfigured);
    }

    public void UpdateModelAvailability(bool? configured)
    {
        SetupInfoBar.IsOpen = configured == false;
    }

    private void OnConfigureAlfred(object sender, RoutedEventArgs e)
    {
        if (_api != null) Frame.Navigate(typeof(ModelsPage), _api);
    }

    protected override void OnNavigatedFrom(NavigationEventArgs e)
    {
        base.OnNavigatedFrom(e);
        ActualThemeChanged -= OnActualThemeChanged;
        UiPreferences.Instance.Changed -= OnUiPreferencesChanged;
        _variantResyncTimer?.Stop();
        _pendingVariantResyncTurn = null;
        _viewGeneration++;
    }

    private void OnUiPreferencesChanged()
    {
        DispatcherQueue.TryEnqueue(ForceRebuildAllBubbles);
        ApplyAnimationPreferences();
    }

    private void ApplyAnimationPreferences()
    {
        if (UiPreferences.Instance.Animations)
        {
            if (MessagesPanel.ChildrenTransitions.Count == 0)
                MessagesPanel.ChildrenTransitions.Add(new EntranceThemeTransition { FromVerticalOffset = 12 });
        }
        else
        {
            MessagesPanel.ChildrenTransitions.Clear();
        }
    }

    // ========================================================================
    // Active path helpers
    // ========================================================================

    private List<ChatTurn> GetActivePath()
    {
        var path = new List<ChatTurn>();
        var cur = _root;
        while (cur != null && cur.Variants.Count > 0)
        {
            path.Add(cur);
            cur = cur.Active.NextTurn;
        }
        return path;
    }

    private ChatTurn AppendNewTurn(TurnVariant initial)
    {
        var newTurn = new ChatTurn();
        newTurn.Variants.Add(initial);
        newTurn.ActiveIndex = 0;

        if (_root == null)
        {
            _root = newTurn;
        }
        else
        {
            var path = GetActivePath();
            path[^1].Active.NextTurn = newTurn;
        }
        return newTurn;
    }

    // ========================================================================
    // Envio inicial
    // ========================================================================

    private async void OnSendClick(object sender, RoutedEventArgs e)
    {
        await SendNewMessage();
    }

    private async void OnInputPreviewKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key != VirtualKey.Enter || _isComposingInput) return;
        if (IsInputKeyDown(VirtualKey.Control) != Prefs.SendWithCtrlEnter
            || IsInputKeyDown(VirtualKey.Shift) || IsInputKeyDown(VirtualKey.Menu)
            || IsInputKeyDown(VirtualKey.LeftWindows) || IsInputKeyDown(VirtualKey.RightWindows)) return;

        e.Handled = true;
        if (!e.KeyStatus.WasKeyDown)
            await SendNewMessage();
    }

    private static bool IsInputKeyDown(VirtualKey key) =>
        (Microsoft.UI.Input.InputKeyboardSource.GetKeyStateForCurrentThread(key)
            & Windows.UI.Core.CoreVirtualKeyStates.Down) != 0;

    private void OnInputTextChanged(object sender, TextChangedEventArgs e)
    {
        SendButton.IsEnabled = !string.IsNullOrWhiteSpace(InputBox.Text) || _attachedFiles.Count > 0;
        ChatContext.Draft = InputBox.Text ?? "";
    }

    internal bool IsGenerating => _isSending;

    internal async Task<TokenBudget?> GetDraftTokenBudgetAsync()
    {
        var api = _api;
        if (api == null) return null;

        string? conversationId = ChatContext.ConversationId;
        string draft = ChatContext.Draft.Trim();
        IReadOnlyList<AttachedFileData>? attachments = null;
        if (_attachedFiles.Count > 0)
        {
            if (DocumentSourcesCheckBox.IsChecked == true)
            {
                var sourceFiles = BuildDocumentSourceFiles(_attachedFiles);
                try
                {
                    var sources = await Task.Run(() => DocumentSources.Build(draft, sourceFiles));
                    if (sources.Payload.Count != sourceFiles.Count) return null;
                    attachments = sources.Payload.Select(file => new AttachedFileData
                        { Name = file.Name, Content = file.Content }).ToArray();
                }
                catch (ArgumentException) { return null; }
            }
            else
            {
                attachments = _attachedFiles.Select(file => new AttachedFileData
                    { Name = file.Name, Content = file.Content }).ToArray();
            }

            if (draft.Length == 0) draft = AttachmentOnlyMessage;
        }

        return await api.GetTokenBudgetAsync(conversationId, draft, attachments);
    }

    private static List<DocumentSourceFile> BuildDocumentSourceFiles(IEnumerable<AttachedFileInfo> files) =>
        files.Select(file => new DocumentSourceFile(file.Name,
            file.Pages ?? [new DocumentSourcePage(null, file.Content)])).ToList();

    // Recalcula si el usuario esta pegado al fondo cada vez que cambia la
    // vista (scroll manual o programatico).
    private void OnChatScrollViewChanged(object? sender, ScrollViewerViewChangedEventArgs e)
    {
        double distanceToBottom =
            ChatScroll.ScrollableHeight - ChatScroll.VerticalOffset;
        _stickToBottom = distanceToBottom <= AutoScrollThreshold;
        JumpToBottomButton.Visibility =
            _stickToBottom ? Visibility.Collapsed : Visibility.Visible;
    }

    private void OnJumpToBottom(object sender, RoutedEventArgs e)
    {
        _stickToBottom = true;
        JumpToBottomButton.Visibility = Visibility.Collapsed;
        ChatScroll.ChangeView(null, ChatScroll.ScrollableHeight, null);
    }

    // Desplaza al fondo solo si procede seguir (o si se fuerza, p.ej. al
    // enviar un mensaje nuevo).
    private void ScrollToBottomIfSticky(bool force = false)
    {
        if (force) _stickToBottom = true;
        if (_stickToBottom)
            ChatScroll.ChangeView(null, ChatScroll.ScrollableHeight, null);
    }

    private async Task SendNewMessage()
    {
        if (_api == null || _isSending || _operationBusy || _attachmentReadBusy) return;
        _operationBusy = true;
        int generation = _viewGeneration;
        try
        {
            if (SetupInfoBar.IsOpen)
            {
                await RefreshModelAvailabilityAsync(generation);
                if (generation != _viewGeneration) return;
                if (SetupInfoBar.IsOpen)
                {
                    ShowNotification(InfoBarSeverity.Informational, "Configura un modelo antes de enviar. Tu mensaje sigue en el cuadro de texto.");
                    return;
                }
            }
            if (_attachmentRecoveryConversationId != null &&
                (_attachmentRecoveryConversationId != _conversationId || _attachmentRecoveryTurn == null ||
                 !GetActivePath().Contains(_attachmentRecoveryTurn)))
            {
                ShowNotification(InfoBarSeverity.Warning, "No se pudo asociar el borrador al turno original. Reabre la conversación y comprueba el historial antes de continuar.");
                return;
            }
            if (!await FlushPendingVariantResyncAsync() || generation != _viewGeneration) return;
            if (_conversationId != null && _conversationRevision == null)
            {
                ShowNotification(InfoBarSeverity.Warning, "Reabre la conversación para recuperar su historial antes de enviar.");
                return;
            }
            string question = InputBox.Text.Trim();
            if (string.IsNullOrEmpty(question) && _attachedFiles.Count == 0) return;
            var savedFiles = _attachedFiles.ToList();
            bool rememberNames = savedFiles.Count > 0 && RememberAttachmentNamesCheckBox.IsChecked == true;
            bool includeSources = savedFiles.Count > 0 && DocumentSourcesCheckBox.IsChecked == true;
            bool DraftUnchanged() => InputBox.Text.Trim() == question && _attachedFiles.SequenceEqual(savedFiles) &&
                (savedFiles.Count == 0 || ((RememberAttachmentNamesCheckBox.IsChecked == true) == rememberNames &&
                    (DocumentSourcesCheckBox.IsChecked == true) == includeSources));
            var attachments = savedFiles.Count == 0 ? null : savedFiles.Select(f => new AttachedFileData
                { Name = f.Name, Content = f.Content }).ToList();
            IReadOnlyList<DocumentSourceFragment>? sourceFragments = null;
            var sourceFiles = includeSources ? BuildDocumentSourceFiles(savedFiles) : null;
            if (sourceFiles != null)
            {
                try
                {
                    var sources = await Task.Run(() => DocumentSources.Build(question, sourceFiles));
                    if (generation != _viewGeneration) return;
                    if (!DraftUnchanged())
                    {
                        ShowNotification(InfoBarSeverity.Informational, "Cambió el borrador o los adjuntos. Vuelve a enviar para comprobarlos.");
                        return;
                    }
                    if (sources.Fragments.Count == 0 || sources.Payload.Count != savedFiles.Count)
                    {
                        ShowNotification(InfoBarSeverity.Warning, "No se encontraron fragmentos legibles en todos los archivos. Revisa los adjuntos o usa su texto completo.");
                        return;
                    }
                    attachments = sources.Payload.Select(file => new AttachedFileData
                        { Name = file.Name, Content = file.Content }).ToList();
                    sourceFragments = sources.Fragments;
                }
                catch (ArgumentException)
                {
                    if (generation == _viewGeneration)
                        ShowNotification(InfoBarSeverity.Warning, "No se pudieron preparar las referencias. Revisa los adjuntos y vuelve a intentarlo.");
                    return;
                }
            }
            if (attachments != null)
            {
                var budget = await _api.GetTokenBudgetAsync(
                    draft: string.IsNullOrEmpty(question) ? AttachmentOnlyMessage : question,
                    attachedFiles: attachments);
                if (generation != _viewGeneration) return;
                if (!DraftUnchanged())
                {
                    ShowNotification(InfoBarSeverity.Informational, "Cambió el borrador o los adjuntos. Vuelve a enviar para comprobarlos.");
                    return;
                }
                if (budget?.AdjuntosExcedenContexto == true && budget.MaxTokensContexto > 0)
                {
                    ShowNotification(InfoBarSeverity.Warning, "El texto seleccionado no cabe en el contexto. Reduce o quita archivos y vuelve a intentarlo.");
                    return;
                }
                if (budget is { MaxTokensContexto: > 0, TotalTokensUsados: > 0 })
                {
                    var estimatedPrompt = (long)budget.TotalTokensUsados + budget.TokensReservadosParaRespuesta;
                    if (estimatedPrompt > budget.MaxTokensContexto)
                        ShowNotification(InfoBarSeverity.Warning, "Según la estimación, el texto y la respuesta podrían superar el contexto del modelo. Alfred lo comprobará antes de generar.");
                    else
                        ShowNotification(InfoBarSeverity.Informational, $"El texto ocupa aproximadamente {budget.TotalTokensUsados:N0} de {budget.MaxTokensContexto:N0} tokens.");
                }
            }
            await EnsureConversationCreated();
            if (generation != _viewGeneration) return;
            if (!DraftUnchanged())
            {
                ShowNotification(InfoBarSeverity.Informational, "Cambió el borrador o los adjuntos. Vuelve a enviar para comprobarlos.");
                return;
            }
            if (_conversationId == null)
            {
                ShowNotification(InfoBarSeverity.Error, "No se pudo crear la conversación. Vuelve a intentarlo.");
                return;
            }
            ChatTurn? recoveryTurn = _attachmentRecoveryTurn;
            if (recoveryTurn != null && (!_historyRepresentable || GetActivePath().LastOrDefault() != recoveryTurn))
            {
                ShowNotification(InfoBarSeverity.Warning, "No se puede corregir este turno sin revisar el historial. Reabre la conversación.");
                return;
            }
            var variant = new TurnVariant
            {
                UserText = question,
                AttachmentNames = savedFiles.Count == 0 ? null : savedFiles.Select(f => f.Name).ToList(),
                Attachments = attachments,
                SourceFiles = sourceFiles,
                SourceFragments = sourceFragments,
                RememberAttachmentNames = rememberNames,
                Pending = true,
            };
            InputBox.Text = "";
            ChatContext.Draft = "";
            ClearAttachments();
            ChatTurn turn;
            List<HistoryMessage>? historyPrefix = null;
            if (recoveryTurn != null)
            {
                turn = recoveryTurn;
                turn.Variants.Add(variant);
                turn.ActiveIndex = turn.Variants.Count - 1;
                historyPrefix = BuildActiveHistory(turn);
            }
            else turn = AppendNewTurn(variant);
            _stickToBottom = true;
            RebuildAllBubbles();
            bool ok = await GenerateForActiveVariantAsync(variant, attachments, historyPrefix);
            if (generation != _viewGeneration) return;
            bool rejectedAttachments = !ok && variant.ErrorDetails == "attachment_context_exceeded";
            if (rejectedAttachments && variant.UserTurnSaved == true)
            {
                _attachmentRecoveryTurn = turn;
                _attachmentRecoveryConversationId = _conversationId;
                _attachmentRecoveryRevision = _conversationRevision;
                _attachmentRecoveryQuestion = BuildUserMessageForResync(variant);
            }
            else if (ok || (recoveryTurn != null && variant.UserTurnSaved == true))
            {
                ClearAttachmentRecovery();
            }
            if (!ok && (variant.UserTurnSaved != true || rejectedAttachments))
            {
                if (string.IsNullOrEmpty(InputBox.Text)) InputBox.Text = question;
                ChatContext.Draft = InputBox.Text;
                foreach (var file in savedFiles)
                    if (!_attachedFiles.Any(f => f.Name == file.Name)) _attachedFiles.Add(file);
                UpdateAttachmentPanel();
                if (savedFiles.Count > 0)
                {
                    RememberAttachmentNamesCheckBox.IsChecked = rememberNames;
                    DocumentSourcesCheckBox.IsChecked = includeSources;
                }
            }
        }
        finally { _operationBusy = false; }
    }

    private async Task EnsureConversationCreated()
    {
        if (_conversationId != null || _api == null) return;
        try
        {
            int generation = _viewGeneration;
            var conv = await _api.CreateConversationAsync();
            if (conv != null && generation == _viewGeneration && _conversationId == null)
            {
                _conversationId = conv.Id;
                _conversationRevision = 0;
                ChatContext.ConversationId = _conversationId;
            }
        }
        catch
        {
            // Sin conversacion seguimos sin persistencia
        }
    }

    private void ClearAttachmentRecovery()
    {
        _attachmentRecoveryTurn = null;
        _attachmentRecoveryConversationId = null;
        _attachmentRecoveryRevision = null;
        _attachmentRecoveryQuestion = null;
    }

    // Genera la respuesta del asistente para una variante "Pending". El backend
    // ya debe estar sincronizado con el path activo hasta el turno previo.
    private async Task<bool> GenerateForActiveVariantAsync(TurnVariant variant,
        List<AttachedFileData>? attachments, List<HistoryMessage>? historyPrefix = null)
    {
        if (_api == null) return false;

        int generation = _viewGeneration;
        string? conversationId = _conversationId;
        _isSending = true;
        ChatContext.NotifyChanged();
        SendButton.IsEnabled = false;
        SendButton.Visibility = Visibility.Collapsed;
        StopButton.Visibility = Visibility.Visible;
        StopButton.IsEnabled = true;
        WelcomePanel.Visibility = Visibility.Collapsed;

        LoadingIndicator.Visibility = Visibility.Visible;
        LoadingText.Text = (attachments != null && attachments.Count > 0)
            ? "Procesando archivos y generando respuesta…"
            : "Alfred está pensando…";
        StartLoadingTips();
        AnnounceLiveRegion(LoadingText);

        var requestCts = new CancellationTokenSource();
        _streamCts = requestCts;
        _streamGeneration = generation;
        _activeRequestId = 0;
        _stopRequested = false;
        _stopRequestSent = false;
        bool firstToken = true;
        // El lector SSE es el único escritor de sb; la cola visual tiene su
        // propio búfer protegido y como máximo un despacho programado.
        var sb = new System.Text.StringBuilder();
        var renderBuffer = new System.Text.StringBuilder();
        var renderLock = new object();
        bool renderScheduled = false;
        bool renderOpen = true;
        bool? userTurnSaved = null;

        void CloseRender()
        {
            lock (renderLock) { renderOpen = false; renderBuffer.Clear(); }
        }

        async Task ScheduleRenderAsync()
        {
            await Task.Delay(33).ConfigureAwait(false);
            if (!DispatcherQueue.TryEnqueue(() =>
            {
                string block;
                lock (renderLock)
                {
                    if (!renderOpen) { renderScheduled = false; return; }
                    block = renderBuffer.ToString();
                    renderBuffer.Clear();
                    renderScheduled = false;
                }
                if (generation != _viewGeneration || conversationId != _conversationId ||
                    !_isSending || !ReferenceEquals(_streamCts, requestCts) || block.Length == 0) return;
                if (firstToken)
                {
                    firstToken = false;
                    if (!_stopRequested)
                    {
                        StopLoadingTips();
                        LoadingIndicator.Visibility = Visibility.Collapsed;
                    }
                    _liveBubble?.Text.Inlines.Clear();
                }
                if (_liveBubble != null)
                {
                    _liveBubble.Text.Inlines.Add(new Run { Text = block });
                    ScrollToBottomIfSticky();
                }
            }))
            {
                lock (renderLock) { renderScheduled = false; renderBuffer.Clear(); }
            }
        }

        try
        {
            QueryResponse? response = await _api.SendQueryStreamingAsync(
                BuildUserMessageForResync(variant),
                _conversationId,
                attachments,
                onStarted: id =>
                {
                    DispatcherQueue.TryEnqueue(() =>
                    {
                        if (!ReferenceEquals(_streamCts, requestCts) || _streamGeneration != generation || id <= 0) return;
                        _activeRequestId = id;
                        if (_stopRequested && !_stopRequestSent)
                            _ = RequestRemoteStopAsync(requestCts, generation, id);
                    });
                },
                onToken: tok =>
                {
                    sb.Append(tok);
                    bool schedule = false;
                    lock (renderLock)
                    {
                        if (renderOpen)
                        {
                            renderBuffer.Append(tok);
                            if (!renderScheduled) { renderScheduled = true; schedule = true; }
                        }
                    }
                    if (schedule) _ = ScheduleRenderAsync();
                },
                cancellationToken: requestCts.Token,
                expectedRevision: _conversationRevision,
                historyPrefix: historyPrefix,
                onUserTurnSaved: saved => userTurnSaved = saved,
                rememberAttachmentNames: variant.RememberAttachmentNames && attachments is { Count: > 0 });

            CloseRender();
            if (generation != _viewGeneration || conversationId != _conversationId) return false;
            variant.UserTurnSaved = response?.UserTurnSaved ?? userTurnSaved;
            ConfirmAttachmentNames(variant, response?.AttachmentNamesSaved == true);
            string status = response?.Status ?? "interrupted";
            if (status is not ("completed" or "cancelled" or "interrupted" or "error" or "truncated"))
                status = "interrupted";
            _conversationRevision = response?.Revision;
            variant.Pending = false;
            variant.TimeMs = response?.TimeMs ?? 0;
            variant.FromCache = response?.FromCache ?? false;
            variant.Cancelled = status == "cancelled";
            bool completed = status == "completed" && response?.Revision != null;
            variant.IsError = !completed;
            variant.ErrorDetails = response?.ErrorCode;
            if (response?.ErrorCode == "model_unavailable") SetupInfoBar.IsOpen = true;
            if (completed)
            {
                variant.AssistantText = response!.Answer;
                variant.StructuredResponse = !string.IsNullOrEmpty(response.PromptFormat);
                variant.ReasoningText = response.Reasoning;
                ShowNotification(InfoBarSeverity.Success, "Respuesta completada.");
            }
            else
            {
                string partial = (status is "cancelled" or "truncated") && !string.IsNullOrEmpty(response?.Answer)
                    ? response.Answer : sb.ToString();
                string message = status switch
                {
                    "cancelled" => "Generación detenida.",
                    "truncated" when response?.TerminationReason == "context_limit" => "El modelo alcanzó el límite de contexto.",
                    "truncated" => "El modelo alcanzó el límite de tokens de respuesta.",
                    "error" when response?.ErrorCode == "attachment_context_exceeded" => "Los archivos no caben en el contexto. Reduce o quita adjuntos; no se incluyó ninguno.",
                    "error" when response?.ErrorCode == "invalid_attachments" => "No se pudieron aceptar los adjuntos. Revisa su formato y tamaño; no se incluyó ninguno.",
                    "error" when response?.ErrorCode == "http_413" => "La solicitud es demasiado grande. Reduce o quita adjuntos y vuelve a intentarlo.",
                    "error" when response?.ErrorCode == "http_400" && !string.IsNullOrWhiteSpace(response.ErrorMessage) => response.ErrorMessage,
                    "error" when response?.ErrorCode == "model_unavailable" => "El modelo no está disponible.",
                    "error" when response?.ErrorCode == "conversation_conflict" || response?.RevisionConflict == true => "La conversación cambió. Reábrela antes de continuar.",
                    "error" when response?.ErrorCode == "persistence_failed" => "No se pudo guardar el resultado. Reabre la conversación.",
                    "error" => "No se pudo generar la respuesta.",
                    _ => "La respuesta se interrumpió. Reabre la conversación y comprueba el historial antes de reenviar."
                };
                variant.AssistantText = string.IsNullOrEmpty(partial) ? message :
                    $"{message}\n\nRespuesta parcial (no guardada):\n{partial}";
                ShowNotification(InfoBarSeverity.Warning, message);
            }
            RebuildAllBubbles();
            return completed;
        }
        catch (OperationCanceledException)
        {
            CloseRender();
            if (generation != _viewGeneration || conversationId != _conversationId) return false;
            _conversationRevision = null;
            variant.UserTurnSaved = userTurnSaved;
            string partial = sb.ToString();
            variant.AssistantText = string.IsNullOrEmpty(partial) ? "Generación detenida. Reabre la conversación y comprueba el historial antes de reenviar." :
                $"Generación detenida. Respuesta parcial (no guardada):\n{partial}";
            variant.Pending = false;
            variant.IsError = true;
            variant.Cancelled = true;
            RebuildAllBubbles();
            ShowNotification(InfoBarSeverity.Informational, "Generación detenida. Reabre la conversación antes de continuar.");
            return false;
        }
        catch (Exception ex)
        {
            CloseRender();
            if (generation != _viewGeneration || conversationId != _conversationId) return false;
            _conversationRevision = null;
            variant.UserTurnSaved = userTurnSaved;
            variant.ErrorDetails = ex.Message;
            variant.AssistantText = "No se pudo completar la respuesta. Reabre la conversación y comprueba el historial antes de reenviar.";
            variant.Pending = false;
            variant.IsError = true;
            RebuildAllBubbles();
            return false;
        }
        finally
        {
            CloseRender();
            StopLoadingTips();
            if (ReferenceEquals(_streamCts, requestCts))
            {
                _streamCts = null;
                _activeRequestId = 0;
                _stopRequested = false;
                _stopRequestSent = false;
            }
            requestCts.Dispose();
            _isSending = false;
            ChatContext.NotifyChanged();
            // No puede empezar otro stream mientras _isSending está activo;
            // restaurar controles también si se navegó a esta página en caché.
            {
                LoadingIndicator.Visibility = Visibility.Collapsed;
                StopButton.Visibility = Visibility.Collapsed;
                SendButton.Visibility = Visibility.Visible;
                SendButton.IsEnabled = !string.IsNullOrWhiteSpace(InputBox.Text) || _attachedFiles.Count > 0;
                if (generation == _viewGeneration && conversationId == _conversationId)
                    InputBox.Focus(FocusState.Programmatic);
                _liveBubble = null;
            }
        }
    }

    private void OnStopClick(object sender, RoutedEventArgs e)
    {
        if (!_isSending || _api == null || _streamCts is not { } cts || _stopRequested) return;
        int generation = _streamGeneration;
        _stopRequested = true;
        StopButton.IsEnabled = false;
        StopLoadingTips();
        LoadingText.Text = "Deteniendo...";
        LoadingIndicator.Visibility = Visibility.Visible;
        AnnounceLiveRegion(LoadingText);
        if (_activeRequestId > 0)
            _ = RequestRemoteStopAsync(cts, generation, _activeRequestId);
        else
            _ = StopTimeoutAsync(cts, generation, 0);
    }

    private async Task RequestRemoteStopAsync(CancellationTokenSource cts, int generation, long requestId)
    {
        if (_api == null || requestId <= 0 || !ReferenceEquals(_streamCts, cts) ||
            _streamGeneration != generation || _stopRequestSent) return;
        _stopRequestSent = true;
        bool accepted = await _api.CancelQueryAsync(requestId);
        if (!ReferenceEquals(_streamCts, cts) || _streamGeneration != generation ||
            _activeRequestId != requestId) return;
        if (!accepted && generation == _viewGeneration)
            ShowNotification(InfoBarSeverity.Warning, "No se pudo confirmar la detención; esperando el resultado.");
        await StopTimeoutAsync(cts, generation, requestId);
    }

    private async Task StopTimeoutAsync(CancellationTokenSource cts, int generation, long requestId)
    {
        // También limita la espera si el evento start nunca llega. Si llega,
        // el timeout ligado al id sustituye al que esperaba el inicio.
        await Task.Delay(TimeSpan.FromSeconds(8));
        if (ReferenceEquals(_streamCts, cts) && _streamGeneration == generation &&
            _stopRequested && _activeRequestId == requestId)
        {
            try { cts.Cancel(); }
            catch (ObjectDisposedException) { }
        }
    }

    // ========================================================================
    // Edicion / Regeneracion / Variantes
    // ========================================================================

    private async void OnEditUserBubble(ChatTurn turn, TurnVariant variant)
    {
        if (_isSending || _api == null || _operationBusy || _attachmentRecoveryConversationId != null) return;
        _operationBusy = true;
        int generation = _viewGeneration;
        try
        {

            if (!await FlushPendingVariantResyncAsync() || generation != _viewGeneration) return;
            if (_conversationId != null && _conversationRevision == null)
            {
                ShowNotification(InfoBarSeverity.Warning, "Reabre la conversación antes de continuar.");
                return;
            }
            if (!_historyRepresentable)
            {
                ShowNotification(InfoBarSeverity.Warning, "Este historial contiene mensajes que no se pueden editar sin perder información.");
                return;
            }

            if (!await ConfirmMissingAttachmentContentAsync(variant) || generation != _viewGeneration) return;
            // Inline edit: dialog con TextBox prellenado
            var textBox = new TextBox
            {
                Text = variant.UserText,
                AcceptsReturn = true,
                TextWrapping = TextWrapping.Wrap,
                MinHeight = 100
            };
            var dialog = new ContentDialog
            {
                Title = "Editar mensaje",
                Content = textBox,
                PrimaryButtonText = "Guardar y regenerar",
                CloseButtonText = "Cancelar",
                DefaultButton = ContentDialogButton.Primary,
                XamlRoot = this.XamlRoot
            };
            var result = await ShowDialogSerializedAsync(dialog);
            if (result != ContentDialogResult.Primary || generation != _viewGeneration) return;

            string newText = (textBox.Text ?? "").Trim();
            if (string.IsNullOrEmpty(newText) || newText == variant.UserText) return;

            List<AttachedFileData>? editedAttachments = variant.Attachments;
            IReadOnlyList<DocumentSourceFragment>? editedFragments = variant.SourceFragments;
            if (variant.SourceFiles is { Count: > 0 } sourceFiles)
            {
                var sources = await Task.Run(() => DocumentSources.Build(newText, sourceFiles));
                if (generation != _viewGeneration) return;
                if (sources.Payload.Count != sourceFiles.Count)
                {
                    ShowNotification(InfoBarSeverity.Warning, "No se pudieron seleccionar los fragmentos de la pregunta editada. Revisa los adjuntos.");
                    return;
                }
                editedAttachments = sources.Payload.Select(file => new AttachedFileData
                    { Name = file.Name, Content = file.Content }).ToList();
                editedFragments = sources.Fragments;
            }

            // Nueva variante: mismo turno, nuevo texto de usuario, sin asistente
            var newVariant = new TurnVariant
            {
                UserText = newText,
                AttachmentNames = editedAttachments is { Count: > 0 } ? variant.AttachmentNames : null,
                Attachments = editedAttachments,
                SourceFiles = variant.SourceFiles,
                SourceFragments = editedFragments,
                RememberAttachmentNames = variant.RememberAttachmentNames && editedAttachments is { Count: > 0 },
                Pending = true,
            };
            int previousIndex = turn.ActiveIndex;
            turn.Variants.Add(newVariant);
            turn.ActiveIndex = turn.Variants.Count - 1;

            RebuildAllBubbles();
            var prefix = BuildActiveHistory(turn);
            bool ok = await GenerateForActiveVariantAsync(newVariant, newVariant.Attachments, prefix);
            if (generation != _viewGeneration) return;
            if (!ok)
            {
                newVariant.Pending = false;
                newVariant.IsError = true;
                if (string.IsNullOrEmpty(newVariant.AssistantText))
                    newVariant.AssistantText = "No se pudo sincronizar. Reabre la conversación y vuelve a intentarlo.";
                if (newVariant.UserTurnSaved != true)
                {
                    turn.ActiveIndex = previousIndex;
                    if (newVariant.UserTurnSaved == null) _conversationRevision = null;
                }
                RebuildAllBubbles();
                return;
            }
        }
        finally { _operationBusy = false; }
    }

    private async void OnRegenerateAssistant(ChatTurn turn, TurnVariant variant)
    {
        if (_isSending || _api == null || _operationBusy || _attachmentRecoveryConversationId != null) return;
        _operationBusy = true;
        int generation = _viewGeneration;
        try
        {

            if (!await FlushPendingVariantResyncAsync() || generation != _viewGeneration) return;
            if (_conversationId != null && _conversationRevision == null)
            {
                ShowNotification(InfoBarSeverity.Warning, "Reabre la conversación antes de continuar.");
                return;
            }
            if (!_historyRepresentable)
            {
                ShowNotification(InfoBarSeverity.Warning, "Este historial contiene mensajes que no se pueden editar sin perder información.");
                return;
            }

            if (!await ConfirmMissingAttachmentContentAsync(variant) || generation != _viewGeneration) return;
            var newVariant = new TurnVariant
            {
                UserText = variant.UserText,
                AttachmentNames = variant.Attachments is { Count: > 0 } ? variant.AttachmentNames : null,
                Attachments = variant.Attachments,
                SourceFiles = variant.SourceFiles,
                SourceFragments = variant.SourceFragments,
                RememberAttachmentNames = variant.RememberAttachmentNames && variant.Attachments is { Count: > 0 },
                Pending = true,
            };
            int previousIndex = turn.ActiveIndex;
            turn.Variants.Add(newVariant);
            turn.ActiveIndex = turn.Variants.Count - 1;

            RebuildAllBubbles();
            var prefix = BuildActiveHistory(turn);
            bool ok = await GenerateForActiveVariantAsync(newVariant, newVariant.Attachments, prefix);
            if (generation != _viewGeneration) return;
            if (!ok)
            {
                newVariant.Pending = false;
                newVariant.IsError = true;
                if (string.IsNullOrEmpty(newVariant.AssistantText))
                    newVariant.AssistantText = "No se pudo sincronizar. Reabre la conversación y vuelve a intentarlo.";
                if (newVariant.UserTurnSaved != true)
                {
                    turn.ActiveIndex = previousIndex;
                    if (newVariant.UserTurnSaved == null) _conversationRevision = null;
                }
                RebuildAllBubbles();
                return;
            }
        }
        finally { _operationBusy = false; }
    }

    private void OnSwitchVariant(ChatTurn turn, int delta)
    {
        if (_isSending || _operationBusy || _variantSyncTask is { IsCompleted: false } || _attachmentRecoveryConversationId != null) return;
        int newIdx = turn.ActiveIndex + delta;
        if (newIdx < 0 || newIdx >= turn.Variants.Count) return;
        turn.ActiveIndex = newIdx;

        // Si la variante seleccionada esta pendiente (raro, no deberia ocurrir),
        // no hacer nada mas; si tiene texto, resincronizar backend hasta DESPUES
        // de este turno (para que tokens/budget reflejen el path activo).
        var variant = turn.Active;
        if (variant.Pending)
        {
            RebuildAllBubbles();
            return;
        }

        RebuildAllBubbles();
        QueueVariantResync(turn);
    }

    private void QueueVariantResync(ChatTurn turn)
    {
        _pendingVariantResyncTurn = turn;

        if (_variantResyncTimer == null)
        {
            _variantResyncTimer = new DispatcherTimer
            {
                Interval = TimeSpan.FromMilliseconds(220)
            };
            _variantResyncTimer.Tick += async (_, _) =>
            {
                _variantResyncTimer?.Stop();
                await FlushPendingVariantResyncAsync();
            };
        }

        _variantResyncTimer.Stop();
        _variantResyncTimer.Start();
    }

    private async Task<bool> FlushPendingVariantResyncAsync()
    {
        _variantResyncTimer?.Stop();
        if (_variantSyncTask is { IsCompleted: false } inFlight && !await inFlight) return false;
        var target = _pendingVariantResyncTurn;
        if (target == null) return true;
        _pendingVariantResyncTurn = null;
        int generation = _viewGeneration;
        string? id = _conversationId;
        var task = ResyncBackendIncludingTurnAsync(target);
        _variantSyncTask = task;
        bool ok = await task;
        if (ReferenceEquals(_variantSyncTask, task)) _variantSyncTask = null;
        if (generation != _viewGeneration || id != _conversationId) return false;
        if (!ok && _pendingVariantResyncTurn == null) _pendingVariantResyncTurn = target;
        return ok;
    }

    private Task<bool> ResyncBackendIncludingTurnAsync(ChatTurn target) =>
        ReplaceActivePathAsync(null);

    // Reemplazar una sola vez impide que otra operación observe un historial parcial.
    private async Task<bool> ReplaceActivePathAsync(ChatTurn? stopBefore)
    {
        if (_api == null) return false;
        if (string.IsNullOrEmpty(_conversationId)) return true;
        if (_conversationRevision == null)
        {
            ShowNotification(InfoBarSeverity.Warning,
                "El historial puede haber cambiado. Reabre la conversación antes de continuar.");
            return false;
        }
        if (!_historyRepresentable)
        {
            ShowNotification(InfoBarSeverity.Warning, "Este historial contiene mensajes que no se pueden modificar sin perder información.");
            return false;
        }
        string id = _conversationId;
        int generation = _viewGeneration;
        var messages = BuildActiveHistory(stopBefore);
        var result = await _api.ReplaceConversationMessagesAsync(id, _conversationRevision.Value, messages);
        if (generation != _viewGeneration || id != _conversationId) return false;
        if (result.Revision is long revision)
        {
            _conversationRevision = revision;
            ChatContext.NotifyChanged();
            return true;
        }
        // Un timeout puede haber confirmado la escritura sin que llegue la respuesta.
        if (result.Status == 409 || result.Status == 404 || result.Status == 0)
            _conversationRevision = null;
        ShowNotification(InfoBarSeverity.Warning, result.Status == 409
            ? "La conversación cambió en otro lugar. Reábrela antes de continuar."
            : "No se pudo sincronizar la conversación. Reábrela o vuelve a intentarlo.");
        return false;
    }

    private List<HistoryMessage> BuildActiveHistory(ChatTurn? stopBefore)
    {
        var messages = new List<HistoryMessage>();
        foreach (var turn in GetActivePath())
        {
            if (turn == stopBefore) break;
            var variant = turn.Active;
            string text = BuildUserMessageForResync(variant);
            if (string.IsNullOrEmpty(text)) continue;
            messages.Add(new HistoryMessage { Role = "user", Content = text,
                AttachmentNames = variant.PersistedAttachmentNames?.ToList() ?? [] });
            if (!string.IsNullOrEmpty(variant.AssistantText) && !variant.IsError && !variant.Pending && !variant.Cancelled)
                messages.Add(new HistoryMessage { Role = "assistant", Content = variant.AssistantText });
        }
        return messages;
    }

    private static void ConfirmAttachmentNames(TurnVariant variant, bool namesSaved)
    {
        if (namesSaved && variant.UserTurnSaved == true && variant.RememberAttachmentNames && variant.Attachments is { Count: > 0 })
            variant.PersistedAttachmentNames = variant.Attachments.Select(f => System.IO.Path.GetFileName(f.Name)).ToList();
    }

    private async Task<bool> ConfirmMissingAttachmentContentAsync(TurnVariant variant)
    {
        if (variant.AttachmentNames is not { Count: > 0 } || variant.Attachments is { Count: > 0 }) return true;
        var dialog = new ContentDialog
        {
            Title = "Archivos no adjuntos",
            Content = "Solo se recordaron los nombres. La nueva respuesta usará el mensaje sin esos archivos; vuelve a adjuntarlos para utilizarlos en otra pregunta.",
            PrimaryButtonText = "Continuar sin archivos",
            CloseButtonText = "Cancelar",
            DefaultButton = ContentDialogButton.Close,
            XamlRoot = XamlRoot
        };
        return await ShowDialogSerializedAsync(dialog) == ContentDialogResult.Primary;
    }

    private Expander CreateDocumentSourceLinks(IReadOnlyList<DocumentSourceFragment> fragments)
    {
        var links = new StackPanel { Spacing = 4 };
        foreach (var fragment in fragments)
        {
            string location = fragment.PageNumber is int page ? $"página {page}" :
                fragment.StartLine == fragment.EndLine ? $"línea {fragment.StartLine}" :
                $"líneas {fragment.StartLine} a {fragment.EndLine}";
            string title = $"{fragment.Id} · {fragment.FileName} · {location}";
            var button = new Button
            {
                HorizontalAlignment = HorizontalAlignment.Stretch,
                Content = new TextBlock { Text = title, TextWrapping = TextWrapping.Wrap }
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(button, $"Ver {title}");
            button.Click += async (_, _) =>
            {
                if (!button.IsLoaded || XamlRoot == null) return;
                var dialog = new ContentDialog
                {
                    Title = title, XamlRoot = XamlRoot, CloseButtonText = "Cerrar",
                    Content = new TextBox
                    {
                        Header = "Fragmento", Text = fragment.Text, IsReadOnly = true,
                        AcceptsReturn = true, TextWrapping = TextWrapping.Wrap, MaxHeight = 360
                    }
                };
                await ShowDialogSerializedAsync(dialog);
                if (button.IsLoaded) button.Focus(FocusState.Programmatic);
            };
            links.Children.Add(button);
        }
        return new Expander
        {
            Header = "Fragmentos enviados", Content = links,
            HorizontalAlignment = HorizontalAlignment.Stretch,
            HorizontalContentAlignment = HorizontalAlignment.Stretch
        };
    }

    private static string BuildUserMessageForResync(TurnVariant variant) =>
        !string.IsNullOrEmpty(variant.UserText) ? variant.UserText
        : variant.Attachments is { Count: > 0 } ? AttachmentOnlyMessage : "";

    // ========================================================================
    // Renderizado de burbujas
    // ========================================================================

    private void ForceRebuildAllBubbles()
    {
        // Si cambia tema o densidad durante un flujo, conservar el texto que
        // ya llegó mientras se recrean sus controles visuales.
        string? liveText = _liveBubble == null ? null : GetPlainText(_liveBubble.Text);
        _renderedTurns.Clear();
        MessagesPanel.Children.Clear();
        _liveBubble = null;
        RebuildAllBubbles();
        if (_liveBubble != null && !string.IsNullOrEmpty(liveText) && liveText != "Generando respuesta...")
        {
            _liveBubble.Text.Inlines.Clear();
            _liveBubble.Text.Inlines.Add(new Run { Text = liveText });
        }
    }

    private void RebuildAllBubbles()
    {
        var path = GetActivePath();
        // La ruta puede divergir después de cambiar una variante. Mantener
        // todas las burbujas anteriores evita recrear Markdown y toolbars.
        int common = 0;
        while (common < path.Count && common < _renderedTurns.Count &&
               ReferenceEquals(path[common], _renderedTurns[common].Turn) &&
               ReferenceEquals(path[common].Active, _renderedTurns[common].Variant))
            common++;
        for (int i = _renderedTurns.Count - 1; i >= common; i--)
        {
            MessagesPanel.Children.RemoveAt(i * 2 + 1);
            MessagesPanel.Children.RemoveAt(i * 2);
            _renderedTurns.RemoveAt(i);
        }
        for (int i = 0; i < common; i++)
        {
            var turn = path[i];
            var variant = turn.Active;
            var rendered = _renderedTurns[i];
            bool toolbarChanged = rendered.ActiveIndex != turn.ActiveIndex || rendered.VariantCount != turn.Variants.Count;
            if (toolbarChanged)
                MessagesPanel.Children[i * 2] = CreateUserBubble(turn, variant);
            if (toolbarChanged || rendered.Pending != variant.Pending || rendered.IsError != variant.IsError ||
                rendered.Cancelled != variant.Cancelled || rendered.AssistantText != variant.AssistantText ||
                rendered.ErrorDetails != variant.ErrorDetails || rendered.FromCache != variant.FromCache || rendered.TimeMs != variant.TimeMs)
                MessagesPanel.Children[i * 2 + 1] = CreateAssistantBubble(turn, variant);
            _renderedTurns[i] = new RenderedTurn(turn, variant);
        }
        for (int i = common; i < path.Count; i++)
        {
            var turn = path[i];
            var variant = turn.Active;
            MessagesPanel.Children.Add(CreateUserBubble(turn, variant));
            MessagesPanel.Children.Add(CreateAssistantBubble(turn, variant));
            _renderedTurns.Add(new RenderedTurn(turn, variant));
        }
        if (path.Count == 0) _liveBubble = null;
        WelcomePanel.Visibility = path.Count == 0 ? Visibility.Visible : Visibility.Collapsed;
        // El layout se actualiza en el siguiente turno del despachador.
        if (_stickToBottom) DispatcherQueue.TryEnqueue(() => ScrollToBottomIfSticky());
        if (SearchBar.Visibility == Visibility.Visible && !string.IsNullOrEmpty(SearchBox.Text))
            ScheduleSearchRefresh();
    }

    private void ScheduleSearchRefresh()
    {
        if (_searchRefreshPending) return;
        _searchRefreshPending = true;
        void OnLayoutUpdated(object? sender, object args)
        {
            MessagesPanel.LayoutUpdated -= OnLayoutUpdated;
            _searchRefreshPending = false;
            if (SearchBar.Visibility == Visibility.Visible && !string.IsNullOrEmpty(SearchBox.Text))
                ApplySearch(SearchBox.Text, preserveFocus: true);
        }
        MessagesPanel.LayoutUpdated += OnLayoutUpdated;
    }

    private FrameworkElement CreateUserBubble(ChatTurn turn, TurnVariant variant)
    {
        bool compact = UiPreferences.Instance.Density == UiDensity.Compact;
        double baseSize = UiPreferences.Instance.FontSize;
        Brush userText = ThemedBrushes.Get("AlfredUserBubbleText", Colors.White);
        Brush userBg   = ThemedBrushes.Get("UserBubble", Windows.UI.Color.FromArgb(255, 99, 102, 241));
        Brush dimText  = ThemedBrushes.Get("AlfredTextSecondary", Colors.LightGray);

        var stack = new StackPanel { Spacing = compact ? 2 : 4 };

        string displayText = string.IsNullOrEmpty(variant.UserText) && variant.AttachmentNames != null
            ? "[Archivos adjuntos]"
            : variant.UserText;

        stack.Children.Add(new TextBlock
        {
            Text = displayText,
            TextWrapping = TextWrapping.Wrap,
            FontSize = baseSize,
            Foreground = userText,
            IsTextSelectionEnabled = true,
        });

        if (variant.AttachmentNames is { Count: > 0 })
        {
            stack.Children.Add(BuildAttachmentLine(variant.AttachmentNames, dimText));
            if (variant.Attachments is not { Count: > 0 })
                stack.Children.Add(new TextBlock { Text = "Solo se recuerdan los nombres; vuelve a adjuntar los archivos para usarlos.", TextWrapping = TextWrapping.Wrap, FontSize = 11, Foreground = dimText });
        }

        var border = new Border
        {
            Background = userBg,
            CornerRadius = new CornerRadius(16, 16, 4, 16),
            Padding = compact ? new Thickness(12, 7, 12, 7) : new Thickness(16, 10, 16, 10),
            MaxWidth = 600,
            HorizontalAlignment = HorizontalAlignment.Right,
            Child = stack,
        };

        var toolbar = BuildBubbleToolbar(turn, variant, isUser: true,
            HorizontalAlignment.Right);

        var wrapper = new StackPanel
        {
            HorizontalAlignment = HorizontalAlignment.Right,
            Spacing = 2,
        };
        wrapper.Children.Add(border);
        if (toolbar != null) wrapper.Children.Add(toolbar);
        return wrapper;
    }

    private FrameworkElement CreateAssistantBubble(ChatTurn turn, TurnVariant variant)
    {
        bool compact = UiPreferences.Instance.Density == UiDensity.Compact;
        double baseSize = UiPreferences.Instance.FontSize;
        Brush assistantBg = ThemedBrushes.Get("AssistantBubbleBrush", Windows.UI.Color.FromArgb(255, 31, 41, 55));
        Brush errorBg     = ThemedBrushes.Get("AlfredError", Windows.UI.Color.FromArgb(255, 239, 68, 68));
        Brush dimText     = ThemedBrushes.Get("AlfredTextSecondary", Colors.LightGray);
        Brush textBrush   = ThemedBrushes.Get("AlfredTextPrimary", Windows.UI.Color.FromArgb(255, 230, 232, 238));
        Brush reasoningBg = ThemedBrushes.Get("AlfredReasoningBg", Windows.UI.Color.FromArgb(40, 255, 255, 255));

        var stack = new StackPanel { Spacing = compact ? 2 : 4 };

        if (variant.Pending)
        {
            // Burbuja viva: TextBlock plano que se va llenando con tokens
            var live = new TextBlock
            {
                Text = "Generando respuesta...",
                TextWrapping = TextWrapping.Wrap,
                FontSize = baseSize,
                Foreground = textBrush,
                IsTextSelectionEnabled = false,
            };
            stack.Children.Add(live);
            _liveBubble = new LiveAssistantBubble { Text = live };
        }
        else
        {
            string text = variant.AssistantText ?? "";
            string mainText = text;
            string? reasoningText = variant.ReasoningText;
            if (!variant.IsError && !variant.StructuredResponse)
            {
                var cleaned = ChatMessageCleaner.Clean(text);
                mainText = cleaned.Text;
                reasoningText = cleaned.Reasoning;
            }
            if (variant.Cancelled && !string.IsNullOrEmpty(mainText))
                mainText += "\n\n_(generación detenida)_";

            if (variant.IsError)
            {
                stack.Children.Add(new TextBlock
                {
                    Text = mainText,
                    TextWrapping = TextWrapping.Wrap,
                    FontSize = baseSize,
                    Foreground = new SolidColorBrush(Colors.White),
                    IsTextSelectionEnabled = true,
                });
            }
            else
            {
                var mdPanel = new StackPanel { Spacing = compact ? 4 : 6 };
                foreach (var element in MarkdownRenderer.Render(mainText))
                    mdPanel.Children.Add(element);
                stack.Children.Add(mdPanel);
            }

            if (!variant.IsError && variant.SourceFragments is { Count: > 0 } fragments)
                stack.Children.Add(CreateDocumentSourceLinks(fragments));

            if (!string.IsNullOrEmpty(variant.ErrorDetails))
            {
                stack.Children.Add(new Expander
                {
                    Header = "Detalles técnicos",
                    Content = new TextBlock { Text = variant.ErrorDetails, TextWrapping = TextWrapping.Wrap, IsTextSelectionEnabled = true }
                });
            }
            if (reasoningText != null)
            {
                stack.Children.Add(new Expander
                {
                    Header = new TextBlock
                    {
                        Text = "Análisis interno",
                        FontSize = 11,
                        Foreground = dimText,
                    },
                    Content = new TextBlock
                    {
                        Text = reasoningText,
                        TextWrapping = TextWrapping.Wrap,
                        FontSize = Math.Max(11, baseSize - 2),
                        Foreground = dimText,
                        IsTextSelectionEnabled = true,
                    },
                    Margin = new Thickness(0, 6, 0, 0),
                    HorizontalContentAlignment = HorizontalAlignment.Stretch,
                    HorizontalAlignment = HorizontalAlignment.Stretch,
                    Background = reasoningBg,
                });
            }

            if (variant.TimeMs > 0)
            {
                string meta = variant.TimeMs >= 1000 ? $"{variant.TimeMs / 1000.0:F1}s" : $"{variant.TimeMs:F0}ms";
                if (variant.FromCache)
                    meta += " · cache";
                else if (variant.TimeMs > 200)
                {
                    int approxTokens = Math.Max(1, mainText.Length / 4);
                    double tps = approxTokens / (variant.TimeMs / 1000.0);
                    meta += $" · ~{tps:F1} tok/s";
                }
                stack.Children.Add(new TextBlock
                {
                    Text = meta,
                    FontSize = 10,
                    Foreground = dimText,
                    HorizontalAlignment = HorizontalAlignment.Right,
                });
            }
        }

        var border = new Border
        {
            Background = variant.IsError ? errorBg : assistantBg,
            CornerRadius = new CornerRadius(4, 16, 16, 16),
            Padding = compact ? new Thickness(12, 7, 12, 7) : new Thickness(16, 10, 16, 10),
            MaxWidth = 600,
            HorizontalAlignment = HorizontalAlignment.Left,
            Child = stack,
        };

        var toolbar = BuildBubbleToolbar(turn, variant, isUser: false,
            HorizontalAlignment.Left);

        var wrapper = new StackPanel
        {
            HorizontalAlignment = HorizontalAlignment.Left,
            Spacing = 2,
        };
        wrapper.Children.Add(border);
        if (toolbar != null) wrapper.Children.Add(toolbar);
        return wrapper;
    }

    // Toolbar bajo cada burbuja: variant nav + accion principal (editar/regenerar).
    private FrameworkElement? BuildBubbleToolbar(ChatTurn turn, TurnVariant variant,
        bool isUser, HorizontalAlignment align)
    {
        // Para asistente pendiente no mostramos toolbar
        if (!isUser && variant.Pending) return null;
        // Para usuario sin texto (solo adjuntos) tampoco editamos
        if (isUser && string.IsNullOrEmpty(variant.UserText)) return null;

        Brush dim = ThemedBrushes.Get("AlfredTextSecondary", Colors.LightGray);
        var panel = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 2,
            HorizontalAlignment = align,
            Margin = new Thickness(4, 0, 4, 0),
            Opacity = 0.65,
        };

        // Variant navigation: solo si hay mas de una variante
        if (turn.Variants.Count > 1)
        {
            var prev = MakeIconButton("", "Variante anterior",
                () => OnSwitchVariant(turn, -1));
            prev.IsEnabled = turn.ActiveIndex > 0;
            panel.Children.Add(prev);

            panel.Children.Add(new TextBlock
            {
                Text = $"{turn.ActiveIndex + 1}/{turn.Variants.Count}",
                FontSize = 10,
                Foreground = dim,
                VerticalAlignment = VerticalAlignment.Center,
                Margin = new Thickness(2, 0, 2, 0),
            });

            var next = MakeIconButton("", "Variante siguiente",
                () => OnSwitchVariant(turn, +1));
            next.IsEnabled = turn.ActiveIndex < turn.Variants.Count - 1;
            panel.Children.Add(next);
        }

        if (isUser)
        {
            // Editar
            panel.Children.Add(MakeIconButton("", "Editar mensaje",
                () => OnEditUserBubble(turn, variant)));
        }
        else
        {
            // Regenerar
            panel.Children.Add(MakeIconButton("", "Regenerar respuesta",
                () => OnRegenerateAssistant(turn, variant)));
            // Copiar
            panel.Children.Add(MakeIconButton("", "Copiar al portapapeles",
                () => CopyToClipboard(variant.AssistantText ?? "")));
        }

        return panel;
    }

    private static Button MakeIconButton(string glyph, string tooltip, Action onClick)
    {
        var btn = new Button
        {
            Padding = new Thickness(4, 2, 4, 2),
            Background = new SolidColorBrush(Colors.Transparent),
            BorderThickness = new Thickness(0),
            Content = new FontIcon { Glyph = glyph, FontSize = 12 },
        };
        ToolTipService.SetToolTip(btn, tooltip);
        Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(btn, tooltip);
        btn.Click += (_, _) => onClick();
        return btn;
    }

    private void CopyToClipboard(string text)
    {
        if (string.IsNullOrEmpty(text)) return;
        var dp = new DataPackage();
        dp.SetText(text);
        Clipboard.SetContent(dp);
        ShowNotification(InfoBarSeverity.Success, "Copiado al portapapeles.");
    }

    private static FrameworkElement BuildAttachmentLine(List<string> names, Brush dim)
    {
        var p = new StackPanel
        {
            Orientation = Orientation.Horizontal,
            Spacing = 6,
            Margin = new Thickness(0, 4, 0, 0),
        };
        p.Children.Add(new FontIcon { Glyph = "", FontSize = 12, Foreground = dim });
        p.Children.Add(new TextBlock
        {
            Text = string.Join(", ", names),
            FontSize = 11,
            FontStyle = Windows.UI.Text.FontStyle.Italic,
            Foreground = dim,
            TextTrimming = TextTrimming.CharacterEllipsis,
            MaxWidth = 400,
        });
        return p;
    }

    // ========================================================================
    // Loading tips
    // ========================================================================

    private void StartLoadingTips()
    {
        _loadingStarted = DateTime.UtcNow;
        _loadingTipIndex = 0;
        LoadingHint.Text = LoadingTips[0];

        _loadingTipsTimer?.Stop();
        _loadingTipsTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(2200) };
        _loadingTipsTimer.Tick += (_, _) =>
        {
            _loadingTipIndex = (_loadingTipIndex + 1) % LoadingTips.Length;
            var elapsed = DateTime.UtcNow - _loadingStarted;
            LoadingHint.Text = $"{LoadingTips[_loadingTipIndex]}  ·  {elapsed.TotalSeconds:F0}s";
        };
        _loadingTipsTimer.Start();
    }

    private void StopLoadingTips()
    {
        _loadingTipsTimer?.Stop();
        _loadingTipsTimer = null;
        LoadingHint.Text = "";
    }

    // ========================================================================
    // Busqueda local (Ctrl+F)
    // ========================================================================

    private void OnFindAccelerator(KeyboardAccelerator sender, KeyboardAcceleratorInvokedEventArgs args)
    {
        args.Handled = true;
        OpenSearchBar();
    }

    private void OnEscapeAccelerator(KeyboardAccelerator sender, KeyboardAcceleratorInvokedEventArgs args)
    {
        if (SearchBar.Visibility == Visibility.Visible)
        {
            args.Handled = true;
            CloseSearchBar();
        }
        else if (_isSending)
        {
            // Esc tambien cancela una generacion en curso.
            args.Handled = true;
            OnStopClick(this, new RoutedEventArgs());
        }
    }

    // Construye y muestra el flyout de prompts rapidos desde las preferencias.
    private void OnQuickPromptsOpening(object sender, RoutedEventArgs e)
    {
        var flyout = new MenuFlyout();
        foreach (var prompt in Prefs.QuickPrompts)
        {
            var item = new MenuFlyoutItem { Text = prompt };
            string captured = prompt;
            item.Click += (_, _) =>
            {
                InputBox.Text = captured;
                InputBox.Focus(FocusState.Programmatic);
                InputBox.SelectionStart = InputBox.Text.Length;
            };
            flyout.Items.Add(item);
        }

        if (flyout.Items.Count == 0)
        {
            flyout.Items.Add(new MenuFlyoutItem
            {
                Text = "Sin prompts (configuralos en Ajustes)",
                IsEnabled = false,
            });
        }

        flyout.ShowAt(QuickPromptButton);
    }

    private void OnFocusInputAccelerator(KeyboardAccelerator sender, KeyboardAcceleratorInvokedEventArgs args)
    {
        args.Handled = true;
        InputBox.Focus(FocusState.Programmatic);
        InputBox.SelectAll();
    }

    private void OnNewConversationAccelerator(KeyboardAccelerator sender, KeyboardAcceleratorInvokedEventArgs args)
    {
        args.Handled = true;
        StartNewConversation();
    }

    // Reinicia el estado a una conversacion nueva (sin persistir todavia:
    // la conversacion se crea al enviar el primer mensaje).
    private void StartNewConversation()
    {
        if (_isSending || _operationBusy || _variantSyncTask is { IsCompleted: false }) return;
        _variantResyncTimer?.Stop();
        _pendingVariantResyncTurn = null;
        _viewGeneration++;
        _conversationRevision = null;
        _historyRepresentable = true;
        ClearAttachmentRecovery();
        _conversationId = null;
        ChatContext.ConversationId = null;
        _root = null;
        MessagesPanel.Children.Clear();
        _renderedTurns.Clear();
        WelcomePanel.Visibility = Visibility.Visible;
        InputBox.Text = "";
        InputBox.Focus(FocusState.Programmatic);
    }

    private void OpenSearchBar()
    {
        SearchBar.Visibility = Visibility.Visible;
        SearchBox.Focus(FocusState.Programmatic);
        SearchBox.SelectAll();
        if (!string.IsNullOrEmpty(SearchBox.Text))
            ApplySearch(SearchBox.Text);
    }

    private void CloseSearchBar()
    {
        SearchBar.Visibility = Visibility.Collapsed;
        ClearSearchHighlights();
        _searchHits.Clear();
        _searchHitIndex = -1;
        SearchCount.Text = "";
    }

    private void OnSearchClose(object sender, RoutedEventArgs e) => CloseSearchBar();

    private void OnSearchTextChanged(object sender, TextChangedEventArgs e)
    {
        ApplySearch(SearchBox.Text);
    }

    private void OnSearchKeyDown(object sender, KeyRoutedEventArgs e)
    {
        if (e.Key == VirtualKey.Enter)
        {
            e.Handled = true;
            bool shift = (Microsoft.UI.Input.InputKeyboardSource.GetKeyStateForCurrentThread(VirtualKey.Shift)
                & Windows.UI.Core.CoreVirtualKeyStates.Down) == Windows.UI.Core.CoreVirtualKeyStates.Down;
            if (shift) GoToSearchHit(-1); else GoToSearchHit(+1);
        }
        else if (e.Key == VirtualKey.Escape)
        {
            e.Handled = true;
            CloseSearchBar();
        }
    }

    private void OnSearchPrev(object sender, RoutedEventArgs e) => GoToSearchHit(-1);
    private void OnSearchNext(object sender, RoutedEventArgs e) => GoToSearchHit(+1);

    // Implementacion no-destructiva: identificamos los TextBlocks cuyo texto
    // (plano o agregado de inlines) contiene el query, y los marcamos con un
    // Border decorado al hacer navegacion. No alteramos los Inlines del
    // TextBlock para no romper el formato Markdown ya renderizado.
    private void ApplySearch(string query, bool preserveFocus = false)
    {
        TextBlock? previous = preserveFocus && _searchHitIndex >= 0 && _searchHitIndex < _searchHits.Count
            ? _searchHits[_searchHitIndex].TextBlock : null;
        int previousIndex = _searchHitIndex;
        ClearSearchHighlights();
        _searchHits.Clear();
        _searchHitIndex = -1;

        if (string.IsNullOrEmpty(query))
        {
            SearchCount.Text = "";
            return;
        }

        foreach (var child in MessagesPanel.Children)
            FindMatches(child, query);

        if (_searchHits.Count == 0)
        {
            SearchCount.Text = "0";
            return;
        }

        _searchHitIndex = preserveFocus ? _searchHits.FindIndex(hit => ReferenceEquals(hit.TextBlock, previous)) : 0;
        if (_searchHitIndex < 0) _searchHitIndex = preserveFocus ? Math.Clamp(previousIndex, 0, _searchHits.Count - 1) : 0;
        SearchCount.Text = $"{_searchHitIndex + 1}/{_searchHits.Count}";
        FocusHit(_searchHits[_searchHitIndex], bringIntoView: !preserveFocus);
    }

    private void FindMatches(DependencyObject root, string query)
    {
        if (root is TextBlock tb)
        {
            string plain = GetPlainText(tb);
            if (!string.IsNullOrEmpty(plain) &&
                plain.IndexOf(query, StringComparison.OrdinalIgnoreCase) >= 0)
            {
                _searchHits.Add(new SearchHit { TextBlock = tb });
            }
            return;
        }

        int count = Microsoft.UI.Xaml.Media.VisualTreeHelper.GetChildrenCount(root);
        for (int i = 0; i < count; i++)
        {
            var child = Microsoft.UI.Xaml.Media.VisualTreeHelper.GetChild(root, i);
            FindMatches(child, query);
        }
    }

    private static string GetPlainText(TextBlock tb)
    {
        if (!string.IsNullOrEmpty(tb.Text)) return tb.Text;
        var sb = new System.Text.StringBuilder();
        foreach (var inl in tb.Inlines)
            AppendInlineText(inl, sb);
        return sb.ToString();
    }

    private static void AppendInlineText(Inline inl, System.Text.StringBuilder sb)
    {
        switch (inl)
        {
            case Run r: sb.Append(r.Text); break;
            case Span sp:
                foreach (var c in sp.Inlines) AppendInlineText(c, sb);
                break;
            case LineBreak: sb.Append('\n'); break;
        }
    }

    private void ClearSearchHighlights()
    {
        // Quitar el efecto visual del hit actual (si existe). Como no
        // modificamos inlines, no hay nada destructivo que restaurar.
        foreach (var hit in _searchHits)
        {
            if (hit.TextBlock?.FontWeight.Weight == Microsoft.UI.Text.FontWeights.Bold.Weight
                && hit.OriginalWeightSet)
            {
                hit.TextBlock.FontWeight = hit.OriginalWeight;
            }
        }
    }

    private void GoToSearchHit(int delta)
    {
        if (_searchHits.Count == 0) return;

        // Restaurar peso del hit actual antes de mover
        if (_searchHitIndex >= 0 && _searchHitIndex < _searchHits.Count)
        {
            var prev = _searchHits[_searchHitIndex];
            if (prev.OriginalWeightSet)
                prev.TextBlock.FontWeight = prev.OriginalWeight;
        }

        _searchHitIndex = (_searchHitIndex + delta + _searchHits.Count) % _searchHits.Count;
        SearchCount.Text = $"{_searchHitIndex + 1}/{_searchHits.Count}";
        FocusHit(_searchHits[_searchHitIndex]);
    }

    private void FocusHit(SearchHit hit, bool bringIntoView = true)
    {
        try
        {
            // Marcar visualmente el hit actual con peso Bold (capturamos el
            // peso original para restaurarlo despues)
            if (!hit.OriginalWeightSet)
            {
                hit.OriginalWeight = hit.TextBlock.FontWeight;
                hit.OriginalWeightSet = true;
            }
            hit.TextBlock.FontWeight = Microsoft.UI.Text.FontWeights.Bold;

            if (bringIntoView)
                hit.TextBlock.StartBringIntoView(new BringIntoViewOptions
                {
                    AnimationDesired = true,
                    VerticalAlignmentRatio = 0.3,
                });
        }
        catch { }
    }

    // ========================================================================
    // Adjuntos
    // ========================================================================

    private async void OnAttachFile(object sender, RoutedEventArgs e)
    {
        if (_attachmentReadBusy || _operationBusy || _isSending) return;
        if (_attachedFiles.Count >= MaxAttachedFiles)
        {
            ShowNotification(InfoBarSeverity.Warning, $"Maximo {MaxAttachedFiles} archivos permitidos.");
            return;
        }

        _attachmentReadBusy = true;
        try
        {
            var picker = new FileOpenPicker();
            picker.SuggestedStartLocation = PickerLocationId.DocumentsLibrary;
            foreach (var ext in AllowedExtensions)
                picker.FileTypeFilter.Add(ext);

            var hwnd = WinRT.Interop.WindowNative.GetWindowHandle(App.CurrentWindow);
            WinRT.Interop.InitializeWithWindow.Initialize(picker, hwnd);

            var files = await picker.PickMultipleFilesAsync();
            if (files == null || files.Count == 0) return;

            foreach (var file in files)
            {
                if (_attachedFiles.Count >= MaxAttachedFiles)
                {
                    ShowNotification(InfoBarSeverity.Warning,
                        $"Maximo {MaxAttachedFiles} archivos. Algunos no se adjuntaron.");
                    break;
                }

                if (_attachedFiles.Any(f => f.Name == file.Name))
                {
                    ShowNotification(InfoBarSeverity.Warning, $"\"{file.Name}\" ya esta adjunto.");
                    continue;
                }

                await AddAttachedFileAsync(file);
            }
        }
        finally { _attachmentReadBusy = false; }
    }

    // Cap de tamano por archivo: evita cargar en memoria un .txt/.log enorme.
    private const long MaxAttachedFileBytes = 25 * 1024 * 1024;   // 25 MB

    private async Task AddAttachedFileAsync(StorageFile file)
    {
        try
        {
            string extension = System.IO.Path.GetExtension(file.Name).ToLowerInvariant();
            if (!AllowedExtensions.Contains(extension))
            {
                ShowNotification(InfoBarSeverity.Warning, "Este formato no es compatible. Exporta el documento a texto o a PDF con texto.");
                return;
            }
            if (_attachedFiles.Any(f => f.Name.Equals(file.Name, StringComparison.OrdinalIgnoreCase)))
            {
                ShowNotification(InfoBarSeverity.Warning, $"\"{file.Name}\" ya está adjunto.");
                return;
            }
            var props = await file.GetBasicPropertiesAsync();
            if (props.Size > (ulong)MaxAttachedFileBytes)
            {
                ShowNotification(InfoBarSeverity.Warning,
                    $"\"{file.Name}\" supera el limite de {MaxAttachedFileBytes / (1024 * 1024)} MB y no se adjunto.");
                return;
            }

            string content;
            IReadOnlyList<DocumentSourcePage>? pages = null;
            bool isPdf = file.Name.EndsWith(".pdf", StringComparison.OrdinalIgnoreCase);
            if (isPdf && _api == null)
            {
                ShowNotification(InfoBarSeverity.Error, "No se puede extraer el PDF sin conexión al servicio de Alfred.");
                return;
            }
            if (isPdf)
            {
                var buffer = await FileIO.ReadBufferAsync(file);
                byte[] bytes = new byte[buffer.Length];
                using var reader = Windows.Storage.Streams.DataReader.FromBuffer(buffer);
                reader.ReadBytes(bytes);

                var extracted = await _api!.ExtractPdfAsync(file.Name, bytes, pageChunks: true);
                if (extracted == null)
                {
                    ShowNotification(InfoBarSeverity.Error, $"No se pudo leer el PDF \"{file.Name}\". Comprueba que no esté protegido o dañado.");
                    return;
                }
                if (string.IsNullOrWhiteSpace(extracted.Text))
                {
                    ShowNotification(InfoBarSeverity.Warning, $"El PDF \"{file.Name}\" no contiene texto extraíble. Si es escaneado, aplica reconocimiento de texto (OCR) o exporta el contenido como texto.");
                    return;
                }
                content = extracted.Text;
                if (extracted.Chunks is { Count: > 0 } chunks && chunks.All(chunk =>
                    chunk.PageStart > 0 && chunk.PageStart == chunk.PageEnd && chunk.PageEnd <= extracted.Pages))
                    pages = chunks.Select(chunk => new DocumentSourcePage(chunk.PageStart, chunk.Text)).ToList();
            }
            else
            {
                content = await FileIO.ReadTextAsync(file);
            }

            var finalProperties = await file.GetBasicPropertiesAsync();
            if (finalProperties.Size > (ulong)MaxAttachedFileBytes)
            {
                ShowNotification(InfoBarSeverity.Warning, $"\"{file.Name}\" supera 25 MiB y no se adjuntó.");
                return;
            }
            if (string.IsNullOrWhiteSpace(content))
            {
                ShowNotification(InfoBarSeverity.Warning, $"El archivo \"{file.Name}\" no contiene texto para adjuntar.");
                return;
            }
            long textBytes = System.Text.Encoding.UTF8.GetByteCount(content);
            long existingBytes = _attachedFiles.Sum(f => (long)System.Text.Encoding.UTF8.GetByteCount(f.Content));
            if (textBytes > MaxAttachedTextBytes - existingBytes)
            {
                ShowNotification(InfoBarSeverity.Warning, "El texto conjunto de los adjuntos supera 40 MiB. Reduce o quita archivos; se conservan los anteriores.");
                return;
            }
            _attachedFiles.Add(new AttachedFileInfo
            {
                Name = file.Name,
                SizeBytes = (long)props.Size,
                Content = content,
                Pages = pages
            });

            UpdateAttachmentPanel();
            SendButton.IsEnabled = true;

            string sizeStr = FormatFileSize((long)props.Size);
            ShowNotification(InfoBarSeverity.Success, $"Adjunto: {file.Name} ({sizeStr})");
        }
        catch (Exception ex)
        {
            ShowNotification(InfoBarSeverity.Error, $"Error leyendo {file.Name}: {ex.Message}");
        }
    }

    private void UpdateAttachmentPanel()
    {
        ChatContext.NotifyChanged();
        if (AttachmentList.ItemsSource is List<UIElement> oldChips)
        {
            foreach (var elem in oldChips)
                if (elem is Border { Child: StackPanel sp })
                    foreach (var btn in sp.Children.OfType<Button>())
                        btn.Click -= OnRemoveSingleAttachment;
        }
        AttachmentList.ItemsSource = null;

        if (_attachedFiles.Count == 0)
        {
            AttachmentPanel.Visibility = Visibility.Collapsed;
            return;
        }

        AttachmentPanel.Visibility = Visibility.Visible;

        Brush chipBg   = ThemedBrushes.Get("AlfredChipBg",      Windows.UI.Color.FromArgb(48, 99, 102, 241));
        Brush chipName = ThemedBrushes.Get("AlfredTextPrimary", Windows.UI.Color.FromArgb(255, 230, 232, 238));
        Brush chipSize = ThemedBrushes.Get("AlfredChipDimText", Windows.UI.Color.FromArgb(180, 255, 255, 255));

        var chips = _attachedFiles.Select((f, i) =>
        {
            var chip = new Border
            {
                Background = chipBg,
                CornerRadius = new CornerRadius(4),
                Padding = new Thickness(8, 4, 8, 4)
            };

            var panel = new StackPanel { Orientation = Orientation.Horizontal, Spacing = 6 };
            panel.Children.Add(new TextBlock
            {
                Text = f.Name,
                FontSize = 12,
                Foreground = chipName,
                VerticalAlignment = VerticalAlignment.Center,
                MaxWidth = 150,
                TextTrimming = TextTrimming.CharacterEllipsis
            });
            panel.Children.Add(new TextBlock
            {
                Text = FormatFileSize(f.SizeBytes),
                FontSize = 10,
                Foreground = chipSize,
                VerticalAlignment = VerticalAlignment.Center
            });

            var removeBtn = new Button
            {
                Content = new FontIcon { Glyph = "", FontSize = 10 },
                Padding = new Thickness(2),
                Tag = i
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetName(removeBtn, $"Quitar archivo {f.Name}");
            ToolTipService.SetToolTip(removeBtn, $"Quitar archivo {f.Name}");
            removeBtn.Click += OnRemoveSingleAttachment;
            panel.Children.Add(removeBtn);

            chip.Child = panel;
            return (UIElement)chip;
        }).ToList();

        AttachmentList.ItemsSource = chips;
    }

    private void OnDocumentSourcesChanged(object sender, RoutedEventArgs e) => ChatContext.NotifyChanged();

    private void OnRemoveSingleAttachment(object sender, RoutedEventArgs e)
    {
        if (sender is Button btn && btn.Tag is int index && index < _attachedFiles.Count)
        {
            _attachedFiles.RemoveAt(index);
            UpdateAttachmentPanel();
            SendButton.IsEnabled = !string.IsNullOrWhiteSpace(InputBox.Text) || _attachedFiles.Count > 0;
        }
    }

    private void OnRemoveAllAttachments(object sender, RoutedEventArgs e) => ClearAttachments();

    private void ClearAttachments()
    {
        _attachedFiles.Clear();
        RememberAttachmentNamesCheckBox.IsChecked = false;
        DocumentSourcesCheckBox.IsChecked = false;
        UpdateAttachmentPanel();
    }

    // ========================================================================
    // Drag & Drop
    // ========================================================================

    private void OnDragOver(object sender, DragEventArgs e)
    {
        if (e.DataView.Contains(StandardDataFormats.StorageItems))
        {
            e.AcceptedOperation = DataPackageOperation.Copy;
            e.DragUIOverride.Caption = "Adjuntar archivo";
        }
    }

    private async void OnDrop(object sender, DragEventArgs e)
    {
        if (_attachmentReadBusy || _operationBusy || _isSending || !e.DataView.Contains(StandardDataFormats.StorageItems)) return;
        _attachmentReadBusy = true;
        try
        {
            var items = await e.DataView.GetStorageItemsAsync();
            foreach (var item in items)
            {
                if (item is StorageFile file)
                {
                    string ext = System.IO.Path.GetExtension(file.Name).ToLowerInvariant();
                    if (!AllowedExtensions.Contains(ext))
                    {
                        ShowNotification(InfoBarSeverity.Warning,
                            $"Formato no soportado: {ext}. Exporta el documento a texto o a PDF con texto y vuelve a adjuntarlo.");
                        continue;
                    }

                    if (_attachedFiles.Count >= MaxAttachedFiles)
                    {
                        ShowNotification(InfoBarSeverity.Warning,
                            $"Maximo {MaxAttachedFiles} archivos.");
                        break;
                    }

                    await AddAttachedFileAsync(file);
                }
            }
        }
        finally { _attachmentReadBusy = false; }
    }

    // ========================================================================
    // Cargar conversacion existente
    // ========================================================================

    public async Task LoadConversationAsync(string conversationId)
    {
        if (_api == null) return;

        _variantResyncTimer?.Stop();
        _pendingVariantResyncTurn = null;
        int generation = ++_viewGeneration;
        _conversationRevision = null;
        _attachmentRecoveryTurn = null;
        if (_attachmentRecoveryConversationId != conversationId)
            ClearAttachmentRecovery();
        _conversationId = conversationId;
        ChatContext.ConversationId = conversationId;
        _root = null;
        MessagesPanel.Children.Clear();
        _renderedTurns.Clear();
        WelcomePanel.Visibility = Visibility.Collapsed;

        var detail = await _api.GetConversationAsync(conversationId);
        if (generation != _viewGeneration || _conversationId != conversationId) return;
        if (detail == null)
        {
            ShowNotification(InfoBarSeverity.Error, "No se pudo cargar la conversación. Vuelve a abrirla para reintentar.");
            return;
        }
        _conversationRevision = detail.Revision;
        bool hasUser = false;
        bool hasAssistant = false;
        _historyRepresentable = true;
        foreach (var message in detail.Messages)
        {
            if (string.IsNullOrEmpty(message.Content)) { _historyRepresentable = false; break; }
            if (message.Role == "user") { hasUser = true; hasAssistant = false; }
            else if (message.Role == "assistant" && hasUser && !hasAssistant) hasAssistant = true;
            else { _historyRepresentable = false; break; }
        }

        // Reconstruir turnos a partir del historial plano (alternancia user/assistant).
        ChatTurn? lastTurn = null;
        foreach (var msg in detail.Messages)
        {
            if (msg.Role == "user")
            {
                var v = new TurnVariant
                {
                    UserText = msg.Content,
                    AttachmentNames = msg.AttachmentNames?.Select(n => System.IO.Path.GetFileName(n)).Where(n => !string.IsNullOrEmpty(n)).ToList(),
                    PersistedAttachmentNames = msg.AttachmentNames?.Select(n => System.IO.Path.GetFileName(n)).Where(n => !string.IsNullOrEmpty(n)).ToList(),
                    Pending = false,
                };
                var turn = new ChatTurn();
                turn.Variants.Add(v);
                turn.ActiveIndex = 0;

                if (_root == null) _root = turn;
                else if (lastTurn != null) lastTurn.Active.NextTurn = turn;
                lastTurn = turn;
            }
            else if (msg.Role == "assistant" && lastTurn != null)
            {
                lastTurn.Active.AssistantText = msg.Content;
                lastTurn.Active.StructuredResponse = msg.StructuredResponse;
                lastTurn.Active.Pending = false;
            }
        }

        if (_attachmentRecoveryConversationId == conversationId &&
            _attachmentRecoveryRevision != null && detail.Revision == _attachmentRecoveryRevision &&
            lastTurn != null && lastTurn.Active.UserText == _attachmentRecoveryQuestion)
            _attachmentRecoveryTurn = lastTurn;
        else if (_attachmentRecoveryConversationId != null)
        {
            ClearAttachmentRecovery();
            ShowNotification(InfoBarSeverity.Warning, "El historial cambió. Revisa el borrador antes de volver a enviarlo.");
        }
        RebuildAllBubbles();
    }

    // ========================================================================
    // Notificaciones
    // ========================================================================

    private static void AnnounceLiveRegion(UIElement element)
    {
        if (!Microsoft.UI.Xaml.Automation.Peers.AutomationPeer.ListenerExists(
            Microsoft.UI.Xaml.Automation.Peers.AutomationEvents.LiveRegionChanged)) return;
        var peer = Microsoft.UI.Xaml.Automation.Peers.FrameworkElementAutomationPeer.CreatePeerForElement(element);
        peer?.RaiseAutomationEvent(Microsoft.UI.Xaml.Automation.Peers.AutomationEvents.LiveRegionChanged);
    }

    private void ShowNotification(InfoBarSeverity severity, string message)
    {
        NotificationBar.Severity = severity;
        NotificationBar.Message = message;
        NotificationBar.IsOpen = true;
        AnnounceLiveRegion(NotificationBar);

        // Reutilizar un unico timer en vez de crear uno por notificacion
        // (evita DispatcherTimer huerfanos que nunca se disponen).
        _notificationTimer ??= new DispatcherTimer { Interval = TimeSpan.FromSeconds(4) };
        _notificationTimer.Stop();
        _notificationTimer.Tick -= OnNotificationTimerTick;
        _notificationTimer.Tick += OnNotificationTimerTick;
        _notificationTimer.Start();
    }

    private void OnNotificationTimerTick(object? sender, object e)
    {
        NotificationBar.IsOpen = false;
        _notificationTimer?.Stop();
    }

    private static string FormatFileSize(long bytes)
    {
        if (bytes < 1024) return $"{bytes} B";
        if (bytes < 1024 * 1024) return $"{bytes / 1024.0:F1} KB";
        if (bytes < 1024 * 1024 * 1024) return $"{bytes / (1024.0 * 1024.0):F1} MB";
        return $"{bytes / (1024.0 * 1024.0 * 1024.0):F2} GB";
    }

    // ========================================================================
    // Tipos internos
    // ========================================================================

    private sealed class ChatTurn
    {
        public List<TurnVariant> Variants { get; } = new();
        public int ActiveIndex { get; set; }
        public TurnVariant Active => Variants[ActiveIndex];
    }

    private sealed class TurnVariant
    {
        public string UserText { get; set; } = "";
        public List<string>? AttachmentNames { get; set; }
        public List<string>? PersistedAttachmentNames { get; set; }
        public bool RememberAttachmentNames { get; set; }
        public List<AttachedFileData>? Attachments { get; set; }
        public IReadOnlyList<DocumentSourceFile>? SourceFiles { get; set; }
        public IReadOnlyList<DocumentSourceFragment>? SourceFragments { get; set; }
        public string AssistantText { get; set; } = "";
        public bool StructuredResponse { get; set; }
        public string? ReasoningText { get; set; }
        public double TimeMs { get; set; }
        public bool FromCache { get; set; }
        public bool Cancelled { get; set; }
        public bool Pending { get; set; }
        public bool IsError { get; set; }
        public bool? UserTurnSaved { get; set; }
        public string? ErrorDetails { get; set; }
        public ChatTurn? NextTurn { get; set; }
    }

    private sealed class RenderedTurn
    {
        public RenderedTurn(ChatTurn turn, TurnVariant variant)
        {
            Turn = turn;
            Variant = variant;
            ActiveIndex = turn.ActiveIndex;
            VariantCount = turn.Variants.Count;
            Pending = variant.Pending;
            IsError = variant.IsError;
            Cancelled = variant.Cancelled;
            AssistantText = variant.AssistantText;
            ErrorDetails = variant.ErrorDetails;
            FromCache = variant.FromCache;
            TimeMs = variant.TimeMs;
        }
        public ChatTurn Turn { get; }
        public TurnVariant Variant { get; }
        public int ActiveIndex { get; }
        public int VariantCount { get; }
        public bool Pending { get; }
        public bool IsError { get; }
        public bool Cancelled { get; }
        public string AssistantText { get; }
        public string? ErrorDetails { get; }
        public bool FromCache { get; }
        public double TimeMs { get; }
    }

    private sealed class LiveAssistantBubble
    {
        public TextBlock Text { get; init; } = null!;
    }

    private sealed class AttachedFileInfo
    {
        public string Name { get; init; } = "";
        public long SizeBytes { get; init; }
        public string Content { get; init; } = "";
        public IReadOnlyList<DocumentSourcePage>? Pages { get; init; }
    }

    private sealed class SearchHit
    {
        public TextBlock TextBlock { get; init; } = null!;
        public Windows.UI.Text.FontWeight OriginalWeight { get; set; }
        public bool OriginalWeightSet { get; set; }
    }
}
