/* Copyright 2022 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/CmdLineArgs.h"
#include "base/AutoWin.h"
#include "base/UITask.h"
#include "base/Win.h"
#include "base/Http.h"
#include "gui/Dpi.h"

#include "gui/UIModels.h"
#include "gui/Layout.h"
#include "gui/win/WinGui.h"
#include "gui/PlatformFont.h"
#include "gui/Gfx.h"
#include "gui/VirtCtrl.h"

#include "Settings.h"
#include "AppSettings.h"
#include "SumatraPDF.h"
#include "SumatraConfig.h"
#include "MainWindow.h"
#include "AIChatTypes.h"
#include "WindowTab.h"
#include "TextSelection.h"
#include "Selection.h"
#include "AIChatCommon.h"
#include "AIChatPanel.h"
#include "Translations.h"
#include "Theme.h"
#include "DarkMode.h"
#include "SumatraDialogs.h"
#include "shared/PdfToolsCommon.h"
#include "SelectionTranslate.h"
#include "SelectionTranslateCommon.h"
#include "CommandAvailability.h"
#include "SelectionToolbarCommon.h"

//   the selected text, editable
//   ---------------------------------------------- hairline
//   Translation                           (once there is one)
//   the translation
//   ---------------------------------------------- hairline
//   Translate with   [Google               v]
//   From:  [auto     v]   To:  [English     v]
//                             [Close] [Translate]
constexpr int kTranslateTextPadDy = 4;
struct SelectionTranslateWnd : WindowBase {
    ~SelectionTranslateWnd() override;

    HWND hwndOwner = nullptr;
    // the labels and the buttons are virtual controls; the text fields and the
    // drop-downs are real HWNDs
    VirtText* staticPrompt = nullptr;
    DropDown* dropEngine = nullptr;
    Edit* editSrcText = nullptr;
    VirtText* staticFromLabel = nullptr;
    DropDown* dropSrcLang = nullptr;
    VirtText* staticToLabel = nullptr;
    DropDown* dropDstLang = nullptr;
    VirtButton* btnTranslate = nullptr;
    VirtButton* btnClose = nullptr;
    VirtText* staticResultLabel = nullptr;
    Edit* editResult = nullptr;
    // the translation's section and the hairline over it, shown with it
    ILayout* resultBox = nullptr;

    // engine pre-selected in the dropdown when the dialog opens
    TranslateEngine engine = TranslateEngine::Google;
    // AI backend of the in-flight translation (for error formatting)
    AIChatBackend backend = AIChatBackend::Grok;
    bool translating = false;
    bool resultVisible = false;
    // true after the first size-to-content layout
    bool sizeInitialized = false;

    bool Create(HWND owner, Str selText, Str title);
    // initial: size to content and center; later: reflow keeping (or growing) current size
    void Relayout(bool initial = false);
    VirtButton* NewButton(Str text, bool isDefault);
    // the label changes width ("Translate" / "Translating..."), so the row is
    // laid out again
    void SetTranslateButtonText(Str);
    void UpdateTranslateButtonState();
    void ShowTranslationResult(Str text, bool isError);
    void StartTranslation(VirtMouseEvent* ev = nullptr);
    void OnTranslationFinished(bool ok, Str msg);
    void OnCloseClicked(VirtMouseEvent* ev = nullptr);

    void UpdateFont();

    void OnGetMinMaxInfo(WindowBase::GetMinMaxInfoEvent* ev);
    void OnDpiChanged(WindowBase::DpiChangedEvent* ev);
};

static SelectionTranslateWnd* gSelectionTranslateWnd = nullptr;

SelectionTranslateWnd::~SelectionTranslateWnd() = default;

struct SelectionTranslateTaskData {
    // the dialog can be closed and deleted (via ScheduleDelete) while the
    // translation thread runs, so remember only its HWND, never the object.
    // OnTranslateDone re-validates the HWND against gSelectionTranslateWnd.
    HWND hwndDlg = nullptr;
    // prepared on the UI thread, which reads gSettings
    TranslationJob job;
};

struct SelectionTranslateDoneData {
    HWND hwndDlg = nullptr;
    bool ok = false;
    Str msg;
    ~SelectionTranslateDoneData() { str::Free(msg); }
};

static void SelectionTranslateThread(SelectionTranslateTaskData* data);

static void PopulateLanguageDropDown(DropDown* dd, Str initial, bool includeAuto) {
    if (!dd) {
        return;
    }
    StrVec items;
    if (includeAuto) {
        items.Append(kSrcLangAuto);
    }
    for (Str lang : gPopularLanguages) {
        items.Append(lang);
    }
    dd->SetItems(items);
    if (!str::IsEmptyOrWhiteSpace(initial)) {
        dd->SetText(initial);
        for (int i = 0; i < len(items); i++) {
            if (str::EqI(items[i], initial)) {
                CbSetCurrentSelection(dd, i);
                return;
            }
        }
    }
}

// clang-format on

TempStr OsDefaultDestinationLanguageTemp() {
    LANGID langId = GetUserDefaultUILanguage();
    Str name = PrimaryLangIdToEnglishName(PRIMARYLANGID(langId));
    if (name) {
        return name;
    }
    if (SUBLANGID(langId) == SUBLANG_CHINESE_TRADITIONAL) {
        return StrL("Chinese (Traditional)");
    }
    return StrL("English");
}

static void PopulateEngineDropDown(DropDown* dd, TranslateEngine selected) {
    StrVec items;
    int selIdx = 0;
    for (TranslateEngine engine : gAllEngines) {
        if (!IsEngineAvailable(engine)) {
            continue;
        }
        if (engine == selected) {
            selIdx = len(items);
        }
        items.Append(EngineDisplayName(engine));
    }
    if (len(items) == 0) {
        items.Append(EngineDisplayName(TranslateEngine::Google));
    }
    dd->SetItems(items);
    CbSetCurrentSelection(dd, selIdx);
}

TempStr TranslateTempDirTemp() {
    return GetTempDirTemp();
}

TranslateRun RunTranslateCli(Str cmdLine, Str cwd, str::Builder& output) {
    AIChatProcessLaunchResult launch;
    if (!AIChatLaunchProcessWithStdoutPipe(cmdLine, cwd, &launch)) {
        return TranslateRun::LaunchFailed;
    }

    bool exited = AIChatReadUntilExit(launch.hReadPipe, launch.hProcess, 5 * 60 * 1000, output);
    launch.hReadPipe = nullptr;
    if (!exited) {
        TerminateProcess(launch.hProcess, 1);
        AIChatCloseProcess(&launch.hProcess, false);
        return TranslateRun::TimedOut;
    }
    AIChatCloseProcess(&launch.hProcess, false);
    return TranslateRun::Done;
}

// backend: 0=Claude, 1=Grok, 2=Codex, 3=AntiGravity, 4=Custom AI
TempStr SelectionTranslateResultTemp(int backend, Str srcLang, Str dstLang, Str text, int* exitCode) {
    AIChatBackend chatBackend = AIChatBackend::Grok;
    if (backend == 0) {
        chatBackend = AIChatBackend::Claude;
    } else if (backend == 2) {
        chatBackend = AIChatBackend::Codex;
    } else if (backend == 3) {
        chatBackend = AIChatBackend::AntiGravity;
    } else if (backend == 4) {
        chatBackend = AIChatBackend::CustomAPI;
    }
    Str msg;
    bool ok = RunTranslation(chatBackend, srcLang, dstLang, text, msg);
    if (exitCode) {
        *exitCode = ok ? 0 : 1;
    }
    TempStr res = str::DupTemp(msg);
    str::Free(msg);
    return res;
}

// re-pick the dialog font for the window's current DPI and push it to every
// child. DlgUiFont() caches a PlatformFont per size.
void SelectionTranslateWnd::UpdateFont() {
    SetFont(DlgUiFont(kToolDlgTextFontPx));
    HwndSetFontForWindowAndItsChildren(hwnd, GetHFont());
    VirtText* virts[] = {staticPrompt, staticFromLabel, staticToLabel, staticResultLabel, btnTranslate, btnClose};
    for (VirtText* w : virts) {
        if (w) {
            w->font = font;
        }
    }
}

VirtButton* SelectionTranslateWnd::NewButton(Str text, bool isDefault) {
    DlgButtonStyle style = isDefault ? DlgButtonStyle::Filled : DlgButtonStyle::Outline;
    return NewDlgButton(hwnd, text, font, style, isDefault);
}

void SelectionTranslateWnd::SetTranslateButtonText(Str s) {
    if (!btnTranslate) {
        return;
    }
    btnTranslate->SetText(s);
    Relayout();
    btnTranslate->Invalidate();
}

// Moving the dialog to a monitor with a different scaling changes this window's
// DPI, so re-pick the font and re-run the layout: each control's ideal size is
// measured from its font, so they resize with it. Note the Padding insets were
// DpiScale()d once when the layout tree was built and keep their old scale.
void SelectionTranslateWnd::OnDpiChanged(WindowBase::DpiChangedEvent* ev) {
    RECT* r = ev->suggested;
    if (r) {
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    UpdateFont();
    Relayout();
    HwndInvalidate(hwnd, true);
    ev->didHandle = true;
}

void SelectionTranslateWnd::Relayout(bool initial) {
    if (!layout) {
        return;
    }
    if (initial || !sizeInitialized) {
        LayoutAndSizeToContent(layout, 0, 0, hwnd);
        // pick up the virtual controls so we paint them and they get their input
        DoLayout();
        HwndCenterDialog(hwnd, hwndOwner);
        sizeInitialized = true;
        return;
    }
    // keep current client size (or grow if new content needs more space, e.g. result)
    Rect rc = HwndClientRect(hwnd);
    LayoutAndSizeToContent(layout, rc.dx, rc.dy, hwnd);
    DoLayout();
}

void SelectionTranslateWnd::OnGetMinMaxInfo(WindowBase::GetMinMaxInfoEvent* ev) {
    if (!hwnd || !layout || !ev->mmi) {
        return;
    }
    int clientMinDx = layout->MinIntrinsicWidth(Inf);
    int clientMinDy = layout->MinIntrinsicHeight(Inf);
    clientMinDx = std::max(clientMinDx, DpiScale(200));
    clientMinDy = std::max(clientMinDy, DpiScale(150));
    RECT r{0, 0, clientMinDx, clientMinDy};
    DWORD style = (DWORD)GetWindowLongW(hwnd, GWL_STYLE);
    DWORD exStyle = (DWORD)GetWindowLongW(hwnd, GWL_EXSTYLE);
    AdjustWindowRectEx(&r, style, FALSE, exStyle);
    ev->mmi->ptMinTrackSize.x = r.right - r.left;
    ev->mmi->ptMinTrackSize.y = r.bottom - r.top;
}

void SelectionTranslateWnd::UpdateTranslateButtonState() {
    if (!btnTranslate) {
        return;
    }
    TempStr srcLang = dropSrcLang ? dropSrcLang->GetTextTemp() : TempStr{};
    TempStr dstLang = dropDstLang ? dropDstLang->GetTextTemp() : TempStr{};
    TempStr srcText = editSrcText ? editSrcText->GetTextTemp() : TempStr{};
    bool sameLang = LanguagesAreSameTemp(srcLang, dstLang);
    bool hasText = !str::IsEmptyOrWhiteSpace(srcText);
    bool enable = !translating && hasText && !sameLang;
    SetDlgButtonEnabled(btnTranslate, DlgButtonStyle::Filled, enable);
}

void SelectionTranslateWnd::ShowTranslationResult(Str text, bool isError) {
    if (!hwnd) {
        return;
    }
    Str label = isError ? Str(Tr("Error:")) : Str(Tr("Translation:"));
    if (!resultVisible) {
        resultBox->SetVisibility(Visibility::Visible);
        if (staticResultLabel) {
            staticResultLabel->SetVisibility(Visibility::Visible);
        }
        if (editResult) {
            editResult->SetVisibility(Visibility::Visible);
        }
        resultVisible = true;
        Relayout();
    }
    if (staticResultLabel) {
        staticResultLabel->SetText(label);
    }
    if (editResult) {
        editResult->SetText(text);
    }
}

void SelectionTranslateWnd::StartTranslation(VirtMouseEvent*) {
    if (translating) {
        return;
    }
    TempStr srcLang = dropSrcLang ? dropSrcLang->GetTextTemp() : TempStr{};
    TempStr dstLang = dropDstLang ? dropDstLang->GetTextTemp() : TempStr{};
    TempStr text = editSrcText ? editSrcText->GetTextTemp() : TempStr{};
    if (str::IsEmptyOrWhiteSpace(text) || LanguagesAreSameTemp(srcLang, dstLang)) {
        return;
    }

    TranslateEngine curEngine = ResolveEngine(dropEngine ? EngineFromName(dropEngine->GetTextTemp()) : engine);
    MaybeSaveTranslatePrefs(curEngine, srcLang, dstLang);

    if (!EngineIsAI(curEngine)) {
        // Google / DeepL translate in the browser; keep the dialog open so the
        // user can tweak languages or pick a different engine
        TempStr url = BuildTranslateUrlTemp(curEngine, srcLang, dstLang, text);
        if (url) {
            SumatraLaunchBrowser(url);
        }
        return;
    }

    backend = BackendFromEngine(curEngine);
    translating = true;
    if (editSrcText) {
        editSrcText->SetIsEnabled(false);
    }
    if (dropSrcLang) {
        dropSrcLang->SetIsEnabled(false);
    }
    if (dropDstLang) {
        dropDstLang->SetIsEnabled(false);
    }
    if (btnTranslate) {
        SetDlgButtonEnabled(btnTranslate, DlgButtonStyle::Filled, false);
        SetTranslateButtonText(Tr("Translating..."));
    }
    if (resultVisible) {
        resultBox->SetVisibility(Visibility::Collapse);
        if (staticResultLabel) {
            staticResultLabel->SetVisibility(Visibility::Collapse);
        }
        if (editResult) {
            editResult->SetVisibility(Visibility::Collapse);
        }
        resultVisible = false;
        Relayout();
    }

    auto* task = new SelectionTranslateTaskData();
    task->hwndDlg = hwnd;
    Str error;
    if (!PrepareTranslation(backend, srcLang, dstLang, text, task->job, error)) {
        delete task;
        OnTranslationFinished(false, error);
        str::Free(error);
        return;
    }
    RunAsync(MkFunc0(SelectionTranslateThread, task), StrL("SelectionTranslate"));
}

void SelectionTranslateWnd::OnTranslationFinished(bool ok, Str msg) {
    translating = false;
    if (editSrcText) {
        editSrcText->SetIsEnabled(true);
    }
    if (dropSrcLang) {
        dropSrcLang->SetIsEnabled(true);
    }
    if (dropDstLang) {
        dropDstLang->SetIsEnabled(true);
    }
    if (btnTranslate) {
        SetTranslateButtonText(Tr("Translate"));
    }
    TempStr display = ok ? msg : FormatTranslationErrorForDisplayTemp(backend, msg);
    ShowTranslationResult(display, !ok);
    UpdateTranslateButtonState();
}

void SelectionTranslateWnd::OnCloseClicked(VirtMouseEvent*) {
    Close();
}

static void OnTranslateDone(SelectionTranslateDoneData* data) {
    AutoDelete del(data);
    if (!gSelectionTranslateWnd || !IsWindow(gSelectionTranslateWnd->hwnd) ||
        gSelectionTranslateWnd->hwnd != data->hwndDlg) {
        return;
    }
    gSelectionTranslateWnd->OnTranslationFinished(data->ok, data->msg);
}

static void SelectionTranslateThread(SelectionTranslateTaskData* data) {
    AutoDelete del(data);
    Str result;
    bool ok = RunTranslationJob(data->job, result);
    if (!ok && len(result) == 0) {
        result = str::Dup(Tr("Translation failed."));
    }

    auto* done = new SelectionTranslateDoneData();
    done->hwndDlg = data->hwndDlg;
    done->ok = ok;
    done->msg = result;
    uitask::Post(MkFunc0(OnTranslateDone, done), "SelectionTranslateDone");
}

static void TeardownSelectionTranslateWnd() {
    if (!gSelectionTranslateWnd) {
        return;
    }
    SelectionTranslateWnd* w = gSelectionTranslateWnd;
    gSelectionTranslateWnd = nullptr;
    HWND hwndOwner = w->hwndOwner;
    if (hwndOwner) {
        EnableWindow(hwndOwner, TRUE);
        HwndToForeground(hwndOwner);
    }
    w->ScheduleDelete();
}

static void TeardownIfCurrent(void* self) {
    if (gSelectionTranslateWnd == (SelectionTranslateWnd*)self) {
        TeardownSelectionTranslateWnd();
    }
}

static void OnSelectionTranslateClose(WindowBase::CloseEvent* ev) {
    TeardownIfCurrent(ev->e->self);
}

static void OnSelectionTranslateDestroy(WindowBase::DestroyEvent* ev) {
    TeardownIfCurrent(ev->e->self);
}

bool SelectionTranslateWnd::Create(HWND owner, Str selText, Str title) {
    hwndOwner = owner;
    bool isRtl = IsUIRtl();
    Color colTxt = ThemeWindowTextColor();
    Color colBg = ThemeWindowControlBackgroundColor();
    Color colMuted = ThemeWindowDarkerTextColor();
    PlatformFont* fontText = DlgUiFont(kToolDlgTextFontPx);
    PlatformFont* fontMeta = DlgUiFont(kToolDlgMetaFontPx);
    SetFont(fontText);
    {
        CreateCustomArgs args;
        args.title = title;
        args.visible = false;
        // it disables the owner like a modal dialog, so it must stay in front of it
        args.owner = owner;
        // resizable: thick frame; CLIPCHILDREN avoids flicker while resizing
        args.style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN;
        args.font = fontText;
        args.isRtl = isRtl;
        args.bgColor = colBg;
        CreateCustom(args);
    }
    if (!hwnd) {
        return false;
    }
    SetColors(colTxt, colBg);

    auto* vbox = new VBox();
    vbox->alignCross = CrossAxisAlign::Stretch;
    // The two text fields come first and the controls that act on them
    // (engine, languages, buttons) follow, so the dialog reads top to bottom.
    // flex so source/result edits absorb extra height when the window is resized
    {
        Edit::CreateArgs args;
        args.parent = hwnd;
        args.font = fontText;
        args.text = selText;
        args.isMultiLine = true;
        args.withBorder = false;
        args.idealSizeLines = 7;
        args.idealWidthChars = 40;
        args.maxWidthChars = 120;
        args.isRtl = isRtl;
        editSrcText = new Edit();
        editSrcText->SetColors(colTxt, colBg);
        editSrcText->Create(args);
        editSrcText->onTextChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        vbox->AddChild(NewDlgSection(new Padding(editSrcText, DpiScaledInsets(kTranslateTextPadDy, 0))), 1);
    }

    // the translation, under a hairline once there is one
    {
        auto* result = new VBox();
        result->alignCross = CrossAxisAlign::Stretch;
        staticResultLabel = NewDlgLabel(Tr("Translation:"), fontMeta, colMuted, kToolDlgRowDy);
        staticResultLabel->SetVisibility(Visibility::Collapse);
        result->AddChild(staticResultLabel);

        Edit::CreateArgs args;
        args.parent = hwnd;
        args.font = fontText;
        args.isMultiLine = true;
        args.withBorder = false;
        args.idealSizeLines = 6;
        args.idealWidthChars = 40;
        args.maxWidthChars = 120;
        args.isRtl = isRtl;
        editResult = new Edit();
        editResult->SetColors(colTxt, colBg);
        editResult->Create(args);
        SendMessageW(editResult->hwnd, EM_SETREADONLY, TRUE, 0);
        editResult->SetVisibility(Visibility::Collapse);
        result->AddChild(editResult, 1);
        auto* box = new VBox();
        box->alignCross = CrossAxisAlign::Stretch;
        box->AddChild(new VirtLine());
        box->AddChild(NewDlgSection(result), 1);
        box->SetVisibility(Visibility::Collapse);
        resultBox = box;
        vbox->AddChild(box, 1);
    }
    vbox->AddChild(new VirtLine());

    // the engine and the languages, the labels muted
    {
        auto* box = new VBox();
        box->alignCross = CrossAxisAlign::Stretch;
        auto newDropDown = [&](bool editable) {
            DropDown::CreateArgs args;
            args.parent = hwnd;
            args.font = fontText;
            args.isEditable = editable;
            args.isRtl = isRtl;
            auto* d = new DropDown();
            d->Create(args);
            return d;
        };
        auto label = [&](Str s) { return NewDlgLabel(s, fontText, colMuted, kToolDlgRowDy); };

        HBox* engineRow = NewDlgFieldRow();
        staticPrompt = label(Tr("Translate with"));
        engineRow->AddChild(staticPrompt);
        dropEngine = newDropDown(false);
        PopulateEngineDropDown(dropEngine, engine);
        dropEngine->onSelectionChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        engineRow->AddChild(dropEngine, 1);
        box->AddChild(engineRow);

        HBox* langRow = NewDlgFieldRow();
        staticFromLabel = label(Tr("From:"));
        langRow->AddChild(staticFromLabel);
        dropSrcLang = newDropDown(true);
        PopulateLanguageDropDown(dropSrcLang, DefaultSourceLanguageTemp(), true);
        dropSrcLang->onTextChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        dropSrcLang->onSelectionChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        langRow->AddChild(dropSrcLang, 1);
        staticToLabel = label(Tr("To:"));
        langRow->AddChild(staticToLabel);
        dropDstLang = newDropDown(true);
        PopulateLanguageDropDown(dropDstLang, DefaultDestinationLanguageTemp(), false);
        dropDstLang->onTextChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        dropDstLang->onSelectionChanged =
            MkMethod0<SelectionTranslateWnd, &SelectionTranslateWnd::UpdateTranslateButtonState>(this);
        langRow->AddChild(dropDstLang, 1);
        box->AddChild(langRow);

        Vec<VirtText*> labels;
        VecAppend(labels, staticPrompt);
        VecAppend(labels, staticFromLabel);
        AlignDlgLabels(labels);
        vbox->AddChild(NewDlgSection(box));
    }

    btnClose = NewButton(Tr("Close"), false);
    btnClose->onClick = MkMethod1<SelectionTranslateWnd, VirtMouseEvent*, &SelectionTranslateWnd::OnCloseClicked>(this);
    btnTranslate = NewButton(Tr("Translate"), true);
    btnTranslate->onClick =
        MkMethod1<SelectionTranslateWnd, VirtMouseEvent*, &SelectionTranslateWnd::StartTranslation>(this);
    vbox->AddChild(NewDlgFooter(btnClose, btnTranslate));
    layout = vbox;

    Relayout(true);
    UpdateTheme();
    UpdateTranslateButtonState();
    SetIsVisible(true);
    EditSetFocus(editSrcText);
    return true;
}

void ShowSelectionTranslateDialog(WindowTab* tab, TranslateEngine engineIn) {
    if (!tab || !tab->win || !tab->selectionOnPage) {
        return;
    }
    if (!HasPermission(Perm::CopySelection)) {
        return;
    }
    TranslateEngine engine = ResolveEngine(engineIn);
    if (gSelectionTranslateWnd) {
        if (gSelectionTranslateWnd->hwnd && IsWindow(gSelectionTranslateWnd->hwnd)) {
            HwndSetFocus(gSelectionTranslateWnd->hwnd);
            return;
        }
        TeardownSelectionTranslateWnd();
    }

    bool isTextOnlySelection = false;
    TempStr selText = GetSelectedTextTemp(tab, StrL("\n"), isTextOnlySelection);
    if (str::IsEmptyOrWhiteSpace(selText)) {
        return;
    }

    HWND hwndOwner = tab->win->hwndFrame;
    EnableWindow(hwndOwner, FALSE);

    auto* wnd = new SelectionTranslateWnd();
    wnd->hwndOwner = hwndOwner;
    wnd->engine = engine;
    wnd->SetFont(GetAppFont());
    wnd->closeOnEsc = true;
    wnd->closeOnCtrlW = true;
    wnd->onClose = MkFunc1Void<WindowBase::CloseEvent*>(OnSelectionTranslateClose);
    wnd->onDestroy = MkFunc1Void<WindowBase::DestroyEvent*>(OnSelectionTranslateDestroy);
    wnd->onGetMinMaxInfo =
        MkMethod1<SelectionTranslateWnd, WindowBase::GetMinMaxInfoEvent*, &SelectionTranslateWnd::OnGetMinMaxInfo>(wnd);
    wnd->onDpiChanged =
        MkMethod1<SelectionTranslateWnd, WindowBase::DpiChangedEvent*, &SelectionTranslateWnd::OnDpiChanged>(wnd);
    Str title = Tr("Translate");
    if (!wnd->Create(hwndOwner, selText, title)) {
        EnableWindow(hwndOwner, TRUE);
        delete wnd;
        return;
    }

    gSelectionTranslateWnd = wnd;
    HwndToForeground(wnd->hwnd);
}

// --- translation tooltip: a small popup above the selection (Alt+T) ---

static const WCHAR* kTranslateTooltipClass = L"SUMATRA_PDF_TRANSLATE_TOOLTIP";
static const Str kTooltipProgress = StrL("\xE2\x80\xA6"); // "…"
constexpr int kTooltipMaxDx = 360;
constexpr int kTooltipPad = 6;
constexpr int kTooltipGap = 6;
constexpr UINT_PTR kTooltipFocusTimerID = 1;
constexpr UINT kTooltipFocusCheckMs = 250;

struct TranslateTooltip {
    HWND hwnd = nullptr;
    HWND hwndFrame = nullptr;
    // selection in screen coordinates, to place the tooltip
    Rect anchor;
    // a newer Alt+T or a close makes the result of an older translation stale
    int requestId = 0;
};

static TranslateTooltip gTooltip;

struct TooltipTaskData {
    int requestId = 0;
    AIChatBackend backend = AIChatBackend::None;
    TranslationJob job;
};

struct TooltipDoneData {
    int requestId = 0;
    AIChatBackend backend = AIChatBackend::None;
    bool ok = false;
    Str msg;
    ~TooltipDoneData() { str::Free(msg); }
};

static HFONT TooltipFont() {
    return GetAppFont()->GetHFont();
}

static LRESULT CALLBACK WndProcTranslateTooltip(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_MOUSEACTIVATE) {
        return MA_NOACTIVATE;
    }
    // the reader switched to another window or app
    if (msg == WM_TIMER && wp == kTooltipFocusTimerID) {
        if (GetForegroundWindow() != gTooltip.hwndFrame) {
            CloseTranslateTooltip();
        }
        return 0;
    }
    if (msg != WM_PAINT) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);
    HBRUSH bg = CreateSolidBrush(ThemeWindowBackgroundColor());
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);
    TempWStr text = HwndGetTextWTemp(hwnd);
    HGDIOBJ prevFont = SelectObject(hdc, TooltipFont());
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, ThemeWindowTextColor());
    int pad = DpiScale(kTooltipPad);
    InflateRect(&rc, -pad, -pad);
    DrawTextW(hdc, text.s, len(text), &rc, DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(hdc, prevFont);
    EndPaint(hwnd, &ps);
    return 0;
}

static void RegisterTooltipClass() {
    static bool registered = false;
    if (registered) {
        return;
    }
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProcTranslateTooltip;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kTranslateTooltipClass;
    RegisterClassExW(&wc);
    registered = true;
}

// size the tooltip to its text and put it above the anchor, or below when there is no space
static void LayoutTooltip() {
    HWND hwnd = gTooltip.hwnd;
    TempWStr text = HwndGetTextWTemp(hwnd);
    int pad = DpiScale(kTooltipPad);
    RECT rcText = {0, 0, DpiScale(kTooltipMaxDx), 0};
    HDC hdc = GetDC(hwnd);
    HGDIOBJ prevFont = SelectObject(hdc, TooltipFont());
    DrawTextW(hdc, text.s, len(text), &rcText, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
    SelectObject(hdc, prevFont);
    ReleaseDC(hwnd, hdc);

    // WS_BORDER adds one pixel on each side
    int dx = rcText.right + 2 * pad + 2;
    int dy = rcText.bottom + 2 * pad + 2;
    Rect a = gTooltip.anchor;
    int gap = DpiScale(kTooltipGap);
    Rect work = GetWorkAreaRect(a, gTooltip.hwndFrame);
    int x = a.x;
    int y = a.y - gap - dy;
    if (y < work.y) {
        y = a.y + a.dy + gap;
    }
    x = std::clamp(x, work.x, std::max(work.x, work.x + work.dx - dx));
    y = std::clamp(y, work.y, std::max(work.y, work.y + work.dy - dy));
    SetWindowPos(hwnd, HWND_TOP, x, y, dx, dy, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    InvalidateRect(hwnd, nullptr, TRUE);
}

static void SetTooltipText(Str text) {
    HwndSetText(gTooltip.hwnd, text);
    LayoutTooltip();
}

void CloseTranslateTooltip() {
    gTooltip.requestId++;
    if (gTooltip.hwnd) {
        DestroyWindow(gTooltip.hwnd);
    }
    gTooltip.hwnd = nullptr;
    gTooltip.hwndFrame = nullptr;
}

bool IsTranslateTooltipVisible() {
    return gTooltip.hwnd && IsWindowVisible(gTooltip.hwnd);
}

static void OnTooltipTranslateDone(TooltipDoneData* data) {
    AutoDelete del(data);
    if (data->requestId != gTooltip.requestId || !IsTranslateTooltipVisible()) {
        return;
    }
    TempStr text = data->ok ? str::DupTemp(data->msg) : FormatTranslationErrorForDisplayTemp(data->backend, data->msg);
    SetTooltipText(text);
}

static void TooltipTranslateThread(TooltipTaskData* data) {
    AutoDelete del(data);
    auto* done = new TooltipDoneData();
    done->requestId = data->requestId;
    done->backend = data->backend;
    done->ok = RunTranslationJob(data->job, done->msg);
    if (!done->ok && len(done->msg) == 0) {
        done->msg = str::Dup(Tr("Translation failed."));
    }
    uitask::Post(MkFunc0(OnTooltipTranslateDone, done), "TooltipTranslateDone");
}

// The tooltip needs a translation as text: Google and DeepL open a browser, so
// fall back to an available AI engine, Claude Code first.
static TranslateEngine ResolveTooltipEngine() {
    TranslateEngine engine = ResolveEngine(TranslateEngine::Default);
    if (EngineIsAI(engine)) {
        return engine;
    }
    if (IsEngineAvailable(TranslateEngine::Claude)) {
        return TranslateEngine::Claude;
    }
    for (TranslateEngine cand : gAllEngines) {
        if (EngineIsAI(cand) && IsEngineAvailable(cand)) {
            return cand;
        }
    }
    return TranslateEngine::Default;
}

// selection bounds in screen coordinates
static bool SelectionScreenRect(MainWindow* win, Rect& out) {
    Rect sel;
    if (!GetSelectionBounds(win, sel)) {
        return false;
    }
    POINT pt = {sel.x, sel.y};
    ClientToScreen(win->hwndCanvas, &pt);
    out = Rect(pt.x, pt.y, sel.dx, sel.dy);
    return true;
}

void ShowTranslateTooltip(WindowTab* tab) {
    if (!tab || !tab->win || !HasPermission(Perm::CopySelection)) {
        return;
    }
    MainWindow* win = tab->win;
    bool isTextOnlySelection = false;
    TempStr selText = GetSelectedTextTemp(tab, StrL("\n"), isTextOnlySelection);
    if (str::IsEmptyOrWhiteSpace(selText)) {
        return;
    }
    Rect anchor;
    if (!SelectionScreenRect(win, anchor)) {
        return;
    }

    CloseTranslateTooltip();
    RegisterTooltipClass();
    DWORD exStyle = WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    gTooltip.hwnd = CreateWindowExW(exStyle, kTranslateTooltipClass, L"", WS_POPUP | WS_BORDER, 0, 0, 0, 0,
                                    win->hwndFrame, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!gTooltip.hwnd) {
        return;
    }
    gTooltip.hwndFrame = win->hwndFrame;
    gTooltip.anchor = anchor;
    SetTimer(gTooltip.hwnd, kTooltipFocusTimerID, kTooltipFocusCheckMs, nullptr);
    int requestId = ++gTooltip.requestId;

    TranslateEngine engine = ResolveTooltipEngine();
    if (!EngineIsAI(engine)) {
        SetTooltipText(
            Tr("No AI translation engine is available. Install Claude Code, or set up CustomAI in "
               "Advanced Settings."));
        return;
    }
    SetTooltipText(kTooltipProgress);

    TempStr srcLang = DefaultSourceLanguageTemp();
    TempStr dstLang = DefaultDestinationLanguageTemp();
    auto* task = new TooltipTaskData();
    task->requestId = requestId;
    task->backend = BackendFromEngine(engine);
    Str error;
    if (!PrepareTranslation(task->backend, srcLang, dstLang, selText, task->job, error)) {
        SetTooltipText(FormatTranslationErrorForDisplayTemp(task->backend, error));
        str::Free(error);
        delete task;
        return;
    }
    RunAsync(MkFunc0(TooltipTranslateThread, task), StrL("TooltipTranslate"));
}

static bool IsModifierKey(WPARAM key) {
    return key == VK_SHIFT || key == VK_CONTROL || key == VK_MENU || key == VK_LWIN || key == VK_RWIN;
}

// Keys and clicks for the tooltip, before the app's own handling; true if handled.
// A click, the wheel or a key other than Ctrl+C can move the text, so they close
// the tooltip and then do their usual work.
bool TranslateTooltipPreTranslate(const MSG& msg) {
    if (!IsTranslateTooltipVisible()) {
        return false;
    }
    UINT m = msg.message;
    bool isKey = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
    if (isKey && IsModifierKey(msg.wParam)) {
        return false;
    }
    if (m == WM_KEYDOWN && msg.wParam == 'C' && IsCtrlPressed()) {
        CopyTextToClipboard(HwndGetTextTemp(gTooltip.hwnd));
        return true;
    }
    bool isClick = m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN || m == WM_NCLBUTTONDOWN ||
                   m == WM_NCRBUTTONDOWN;
    bool isWheel = m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL;
    if (!isKey && !isClick && !isWheel) {
        return false;
    }
    CloseTranslateTooltip();
    // Esc only closes the tooltip
    return isKey && msg.wParam == VK_ESCAPE;
}
