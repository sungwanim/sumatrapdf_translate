/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

namespace gpui {
struct Ctx;
struct El;
} // namespace gpui

struct MainWindow;
struct WindowTab;

enum class TranslateEngine {
    Default = 0,
    Google,
    DeepL,
    Grok,
    Claude,
    Codex,
    AntiGravity,
    CustomAI,
};

// when translation starts after the Translate dialog opens
enum class TranslateStart {
    OnButton,
    Immediately,
};

void ShowSelectionTranslateDialog(WindowTab* tab, TranslateEngine engine,
                                  TranslateStart start = TranslateStart::OnButton);
bool IsSelectionTranslateDialogVisible();
bool SelectionTranslateOnEnter();
void CloseSelectionTranslateDialog();
gpui::El* SelectionTranslateDialogBuild(MainWindow* win, gpui::Ctx* cx);
TempStr SelectionTranslateResultTemp(int backend, Str srcLang, Str dstLang, Str text, int* exitCode);
