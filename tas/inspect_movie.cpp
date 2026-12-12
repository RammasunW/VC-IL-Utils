#define UNICODE
#define _UNICODE
#include "jp_input_display.h"
#include "jp_movie_file.h"
#include "ui_language.h"

#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>

#include <cstring>
#include <limits>

namespace {
constexpr wchar_t windowClass[] = L"VcTasMovieInspector";
constexpr int openId = 101, goId = 102, goFrameId = 103;
constexpr int saveId = 104, applyId = 105, previewId = 106, verifyId = 107;
constexpr int mouseXId = 108, mouseYId = 109, donorId = 110;
constexpr int margin = 20, headerHeight = 76, detailHeight = 300;
constexpr COLORREF headerColor = RGB(17, 27, 40), titleColor = RGB(239, 246, 252), subtitleColor = RGB(167, 195, 214);

const wchar_t* OrNone(const std::wstring& value) {
    return value.empty() ? L"\u2014" : value.c_str();
}

struct Timeline {
    tas::Settings settings{};
    std::uint64_t rerecords = 0;
    std::vector<jp::InputSample> frames;
};

Timeline ReadTimeline(const std::filesystem::path& path) {
    if (std::filesystem::file_size(path) > jp::movieFileLimit)
        throw std::runtime_error("The movie exceeds the JP controller file limit.");
    std::ifstream file(path, std::ios::binary);
    tas::MovieReader reader(file);
    const auto schema = reader.GetSettings().adapterSchema;
    const auto frameLimit = schema == jp::draftMovieSchema ? jp::captureLimit : jp::authoringFrameLimit;
    if ((schema != jp::movieSchema && jp::BaseMovieSchema(schema) != jp::keyboardMovieSchema && !jp::HasRecordedClock(schema) &&
         schema != jp::draftMovieSchema) ||
        !reader.FrameCount() || reader.FrameCount() > frameLimit)
        throw std::runtime_error("Choose an exported JP Vice City movie or draft.");
    Timeline result{reader.GetSettings(), reader.Rerecords(), std::vector<jp::InputSample>(reader.FrameCount())};
    for (auto& frame : result.frames) {
        if (!jp::DecodeMovieInput(reader.ReadFrame(), frame, schema))
            throw std::runtime_error("The movie contains invalid JP frame input.");
    }
    reader.Finish();
    return result;
}

tas::Movie MakeDraft(const Timeline& timeline) {
    if (timeline.rerecords == (std::numeric_limits<std::uint64_t>::max)())
        throw std::runtime_error("The rerecord count reached the file format limit.");
    auto settings = timeline.settings;
    settings.adapterSchema = jp::draftMovieSchema;
    tas::Movie draft{settings, timeline.rerecords + 1, {}};
    draft.frames.reserve(timeline.frames.size());
    for (const auto& frame : timeline.frames)
        draft.frames.push_back(jp::EncodeMovieFrame(frame.input, {}, frame.keyboardEvents));
    return draft;
}

std::wstring PowerShellQuote(const std::filesystem::path& path) {
    std::wstring quoted = L"'";
    for (const auto ch : path.native()) {
        quoted += ch;
        if (ch == L'\'')
            quoted += ch;
    }
    return quoted + L"'";
}

bool CopyText(HWND window, const std::wstring& text) {
    const auto length = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL buffer = GlobalAlloc(GMEM_MOVEABLE, length);
    if (!buffer)
        return false;
    void* bytes = GlobalLock(buffer);
    if (bytes) {
        std::memcpy(bytes, text.c_str(), length);
        GlobalUnlock(buffer);
        if (OpenClipboard(window)) {
            const bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, buffer);
            CloseClipboard();
            if (copied)
                return true;
        }
    }
    GlobalFree(buffer);
    return false;
}

std::wstring FrameDetails(const jp::InputSample& frame) {
    const auto& input = frame.input;
    std::wstring details;
    auto add = [&](const wchar_t* title, const std::wstring& value) {
        if (!details.empty())
            details += L"\r\n";
        details += title;
        details += OrNone(value);
    };
    add(ui::Text(L"Held keys     ", L"按住的键　"), jp::KeyboardText(input, jp::KeyChange::Held));
    add(ui::Text(L"Pressed        ", L"新按下　"), jp::KeyboardText(input, jp::KeyChange::Pressed));
    add(ui::Text(L"Released       ", L"已松开　"), jp::KeyboardText(input, jp::KeyChange::Released));
    add(ui::Text(L"Mouse now      ", L"当前鼠标　"), jp::MouseText(input.mouseNew));
    add(ui::Text(L"Mouse before   ", L"上帧鼠标　"), jp::MouseText(input.mouseOld));
    add(ui::Text(L"Merged pad now     ", L"当前合并手柄输入　"), jp::ControllerText(input.controllerNew));
    add(ui::Text(L"Merged pad before  ", L"上帧合并手柄输入　"), jp::ControllerText(input.controllerOld));
    add(ui::Text(L"Ordered key events  ", L"按序记录的按键事件　"), jp::KeyboardEventsText(frame.keyboardEvents));
    return details;
}

std::filesystem::path BuildFolder() {
    wchar_t path[32768];
    const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    if (!length || length == std::size(path))
        return {};
    return std::filesystem::path(path).parent_path();
}

std::filesystem::path LatestMovie() {
    const auto build = BuildFolder();
    std::error_code error;
    std::filesystem::path latest;
    std::filesystem::file_time_type latestTime{};
    for (const auto& entry : std::filesystem::directory_iterator(build, error)) {
        if (entry.path().filename().native().rfind(L"jp-", 0) != 0)
            continue;
        const auto movie = entry.path() / L"movie.vctas";
        const auto time = std::filesystem::last_write_time(movie, error);
        if (!error && (latest.empty() || time > latestTime)) {
            latest = movie;
            latestTime = time;
        }
    }
    return latest;
}

class Inspector {
public:
    ~Inspector() {
        if (font_) DeleteObject(font_);
        if (titleFont_) DeleteObject(titleFont_);
        if (headerBrush_) DeleteObject(headerBrush_);
    }

    void Open(const std::filesystem::path& path) {
        if (path.empty())
            return;
        try {
            const auto absolute = std::filesystem::absolute(path);
            auto next = ReadTimeline(absolute);
            auto folder = absolute.parent_path();
            auto draft = next.settings.adapterSchema == jp::draftMovieSchema ? absolute : std::filesystem::path{};
            timeline_ = std::move(next);
            movieFolder_ = std::move(folder);
            draftPath_ = std::move(draft);
            sourceName_ = absolute.filename().wstring();
        } catch (const std::exception& error) {
            FileError(error, ui::Text(L"Could not open movie", L"无法打开录像"));
            return;
        }
        dirty_ = false;
        UpdateSummary();
        const bool retail = jp::HasRetailReplay(timeline_.settings.adapterSchema);
        const bool editable = !retail && timeline_.frames.size() <= jp::captureLimit;
        EnableWindow(apply_, editable);
        EnableWindow(mouseX_, editable);
        EnableWindow(mouseY_, editable);
        EnableWindow(donor_, editable);
        SetWindowTextW(status_, retail ? ui::Text(L"Use Retake from frame to change inputs in a movie with in-game replay.", L"请使用“从指定帧续录”修改含游戏内置回放的录像。") :
            editable ? L"" : ui::Text(L"Draft editing is available for movies up to 1,000 frames.", L"草稿编辑支持最多 1,000 帧的录像。"));
        SetWindowTextW(window_, (ui::Text(L"Vice City TAS Timeline \u2014 ", L"《罪恶都市》TAS 录像检查器 — ") + movieFolder_.filename().wstring()).c_str());
        SetWindowTextW(goFrame_, L"1");
        ListView_SetItemCountEx(list_, static_cast<int>(timeline_.frames.size()), LVSICF_NOINVALIDATEALL);
        InvalidateRect(list_, nullptr, TRUE);
        Select(0);
    }

    static LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            auto* view = static_cast<Inspector*>(create->lpCreateParams);
            view->window_ = window;
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(view));
        }
        auto* view = reinterpret_cast<Inspector*>(GetWindowLongPtrW(window, GWLP_USERDATA));
        return view ? view->Message(message, wParam, lParam) : DefWindowProcW(window, message, wParam, lParam);
    }

private:
    HWND window_ = nullptr, title_ = nullptr, movieName_ = nullptr, open_ = nullptr, save_ = nullptr;
    HWND list_ = nullptr, detailTitle_ = nullptr, details_ = nullptr, goFrame_ = nullptr, go_ = nullptr;
    HWND preview_ = nullptr, verify_ = nullptr, status_ = nullptr, apply_ = nullptr;
    HWND mouseXLabel_ = nullptr, mouseYLabel_ = nullptr, donorLabel_ = nullptr;
    HWND mouseX_ = nullptr, mouseY_ = nullptr, donor_ = nullptr;
    HFONT font_ = nullptr, titleFont_ = nullptr;
    HBRUSH headerBrush_ = nullptr;
    std::filesystem::path movieFolder_, draftPath_;
    std::wstring sourceName_;
    Timeline timeline_;
    bool dirty_ = false;

    void FileError(const std::exception& error, const wchar_t* title) const {
        const std::string reason(error.what());
        const std::wstring message(reason.begin(), reason.end());
        MessageBoxW(window_, message.c_str(), title, MB_OK | MB_ICONEXCLAMATION);
    }

    void UpdateSummary() {
        const auto name = draftPath_.empty() ? sourceName_ : draftPath_.filename().wstring();
        auto summary = name + L"   \u2022   " + std::to_wstring(timeline_.frames.size()) + ui::Text(L" frames", L" 帧");
        if (dirty_)
            summary += ui::Text(L"   \u2022   Unsaved edits", L"   •   有未保存的编辑");
        SetWindowTextW(movieName_, summary.c_str());
        EnableWindow(save_, dirty_);
        EnableWindow(preview_, !dirty_ && !draftPath_.empty());
        EnableWindow(verify_, !dirty_ && !draftPath_.empty());
    }

    std::wstring RowText(int index, int column) const {
        if (index < 0 || static_cast<std::size_t>(index) >= timeline_.frames.size())
            return {};
        const auto& frame = timeline_.frames[static_cast<std::size_t>(index)];
        const auto& input = frame.input;
        switch (column) {
        case 0: return std::to_wstring(index + 1);
        case 1: return jp::KeyboardText(input, jp::KeyChange::Pressed);
        case 2: return jp::KeyboardText(input, jp::KeyChange::Held);
        case 3: return jp::MouseAxisText(jp::MouseAxis(input.mouseNew, jp::mouseXOffset));
        case 4: return jp::MouseAxisText(jp::MouseAxis(input.mouseNew, jp::mouseYOffset));
        case 5: return jp::MouseButtonsText(input.mouseNew);
        case 6: return jp::KeyboardEventsText(frame.keyboardEvents);
        default: return {};
        }
    }

    HWND Child(const wchar_t* kind, const wchar_t* text, DWORD style, DWORD extended = 0, int id = 0) {
        const auto child = CreateWindowExW(extended, kind, text, WS_CHILD | WS_VISIBLE | style,
                                          0, 0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                          GetModuleHandleW(nullptr), nullptr);
        if (child)
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font_), FALSE);
        return child;
    }

    bool Init() {
        font_ = CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                           CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                           ui::Text(L"Segoe UI", L"Microsoft YaHei UI"));
        titleFont_ = CreateFontW(-25, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                ui::Text(L"Segoe UI", L"Microsoft YaHei UI"));
        headerBrush_ = CreateSolidBrush(headerColor);
        title_ = Child(L"STATIC", ui::Text(L"Movie timeline", L"录像时间轴"), SS_LEFT);
        movieName_ = Child(L"STATIC", ui::Text(L"Open a JP movie or draft", L"打开日版录像或草稿"), SS_LEFT | SS_ENDELLIPSIS);
        open_ = Child(L"BUTTON", ui::Text(L"Open movie\u2026", L"打开录像…"), WS_TABSTOP | BS_PUSHBUTTON, 0, openId);
        save_ = Child(L"BUTTON", ui::Text(L"Save draft\u2026", L"保存草稿…"), WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, 0, saveId);
        goFrame_ = Child(L"EDIT", L"", WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, goFrameId);
        go_ = Child(L"BUTTON", ui::Text(L"Go to frame", L"跳到指定帧"), WS_TABSTOP | BS_PUSHBUTTON, 0, goId);
        preview_ = Child(L"BUTTON", ui::Text(L"Copy preview command", L"复制预览命令"), WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, 0, previewId);
        verify_ = Child(L"BUTTON", ui::Text(L"Copy verify command", L"复制校验命令"), WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, 0, verifyId);
        list_ = Child(WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | LVS_OWNERDATA,
                      WS_EX_CLIENTEDGE);
        detailTitle_ = Child(L"STATIC", ui::Text(L"Frame input", L"帧输入"), SS_LEFT);
        mouseXLabel_ = Child(L"STATIC", ui::Text(L"Mouse X", L"鼠标 X"), SS_LEFT);
        mouseX_ = Child(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, mouseXId);
        mouseYLabel_ = Child(L"STATIC", ui::Text(L"Mouse Y", L"鼠标 Y"), SS_LEFT);
        mouseY_ = Child(L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, mouseYId);
        donorLabel_ = Child(L"STATIC", ui::Text(L"Copy from frame", L"复制指定帧"), SS_LEFT);
        donor_ = Child(L"EDIT", L"", WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL, WS_EX_CLIENTEDGE, donorId);
        apply_ = Child(L"BUTTON", ui::Text(L"Apply to frame", L"应用到此帧"), WS_TABSTOP | BS_PUSHBUTTON | WS_DISABLED, 0, applyId);
        details_ = Child(L"EDIT", L"", WS_TABSTOP | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL, WS_EX_CLIENTEDGE);
        status_ = Child(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS);
        if (!font_ || !titleFont_ || !headerBrush_ || !title_ || !movieName_ || !open_ || !goFrame_ || !go_ ||
            !list_ || !detailTitle_ || !details_ || !save_ || !preview_ || !verify_ || !status_ || !apply_ ||
            !mouseXLabel_ || !mouseX_ || !mouseYLabel_ || !mouseY_ || !donorLabel_ || !donor_)
            return false;
        SendMessageW(title_, WM_SETFONT, reinterpret_cast<WPARAM>(titleFont_), FALSE);
        SendMessageW(goFrame_, EM_SETLIMITTEXT, 6, 0);
        SendMessageW(donor_, EM_SETLIMITTEXT, 4, 0);
        SendMessageW(mouseX_, EM_SETLIMITTEXT, 40, 0);
        SendMessageW(mouseY_, EM_SETLIMITTEXT, 40, 0);
        SendMessageW(details_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(8, 8));
        ListView_SetExtendedListViewStyle(list_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_LABELTIP);
        const wchar_t* labels[]{ui::Text(L"Frame", L"帧"), ui::Text(L"Pressed keys", L"新按下"),
            ui::Text(L"Held keys", L"按住的键"), ui::Text(L"Mouse X", L"鼠标 X"), ui::Text(L"Mouse Y", L"鼠标 Y"),
            ui::Text(L"Mouse buttons", L"鼠标按键"), ui::Text(L"Key events", L"按键事件")};
        const int widths[]{62, 127, 143, 92, 92, 119, 146};
        for (int i = 0; i < static_cast<int>(std::size(labels)); ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_FMT | LVCF_WIDTH | LVCF_TEXT;
            column.fmt = i == 0 || i == 3 || i == 4 ? LVCFMT_RIGHT : LVCFMT_LEFT;
            column.cx = widths[i];
            column.pszText = const_cast<wchar_t*>(labels[i]);
            ListView_InsertColumn(list_, i, &column);
        }
        return true;
    }

    void Layout(int width, int height) {
        const int content = width - 2 * margin;
        const int detailTop = height - detailHeight;
        MoveWindow(title_, margin, 10, width - 315, 33, TRUE);
        MoveWindow(movieName_, margin, 44, width - 315, 23, TRUE);
        MoveWindow(open_, width - 147, 20, 127, 34, TRUE);
        MoveWindow(save_, width - 282, 20, 127, 34, TRUE);
        MoveWindow(goFrame_, margin, headerHeight + 13, 75, 29, TRUE);
        MoveWindow(go_, margin + 83, headerHeight + 13, 112, 29, TRUE);
        MoveWindow(preview_, width - 385, headerHeight + 13, 184, 29, TRUE);
        MoveWindow(verify_, width - 193, headerHeight + 13, 173, 29, TRUE);
        MoveWindow(list_, margin, headerHeight + 54, content, detailTop - headerHeight - 66, TRUE);
        MoveWindow(detailTitle_, margin, detailTop, content, 24, TRUE);
        const int editTop = detailTop + 28;
        MoveWindow(mouseXLabel_, margin, editTop + 4, 70, 22, TRUE);
        MoveWindow(mouseX_, margin + 72, editTop, 88, 27, TRUE);
        MoveWindow(mouseYLabel_, margin + 170, editTop + 4, 70, 22, TRUE);
        MoveWindow(mouseY_, margin + 242, editTop, 88, 27, TRUE);
        MoveWindow(donorLabel_, margin + 341, editTop + 4, 125, 22, TRUE);
        MoveWindow(donor_, margin + 469, editTop, 53, 27, TRUE);
        MoveWindow(apply_, margin + 534, editTop, 140, 27, TRUE);
        MoveWindow(details_, margin, detailTop + 63, content, detailHeight - 96, TRUE);
        MoveWindow(status_, margin, height - 29, content, 22, TRUE);
        InvalidateRect(window_, nullptr, TRUE);
    }

    void OpenDialog() {
        wchar_t path[32768]{};
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof dialog;
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = ui::Text(L"Vice City TAS movies and drafts\0*.vctas;*.vctdraft\0",
                                      L"《罪恶都市》TAS 录像和草稿\0*.vctas;*.vctdraft\0");
        dialog.lpstrFile = path;
        dialog.nMaxFile = static_cast<DWORD>(std::size(path));
        dialog.lpstrInitialDir = movieFolder_.empty() ? nullptr : movieFolder_.c_str();
        dialog.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&dialog) && ConfirmDiscard())
            Open(path);
    }

    bool ConfirmDiscard() const {
        return !dirty_ || MessageBoxW(window_, ui::Text(L"Discard unsaved draft edits?", L"放弃草稿中未保存的编辑？"), ui::Text(L"Unsaved edits", L"未保存的编辑"),
                                     MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
    }

    void SaveDraft() {
        if (!dirty_)
            return;
        const auto name = draftPath_.empty() ? L"draft.vctdraft" : draftPath_.filename().wstring();
        const auto folder = draftPath_.empty() ? movieFolder_ : draftPath_.parent_path();
        wchar_t path[32768]{};
        wcscpy_s(path, name.c_str());
        OPENFILENAMEW dialog{};
        dialog.lStructSize = sizeof dialog;
        dialog.hwndOwner = window_;
        dialog.lpstrFilter = ui::Text(L"Vice City TAS drafts (*.vctdraft)\0*.vctdraft\0",
                                      L"《罪恶都市》TAS 草稿 (*.vctdraft)\0*.vctdraft\0");
        dialog.lpstrFile = path;
        dialog.nMaxFile = static_cast<DWORD>(std::size(path));
        dialog.lpstrInitialDir = folder.c_str();
        dialog.lpstrDefExt = L"vctdraft";
        dialog.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetSaveFileNameW(&dialog))
            return;
        try {
            std::filesystem::path destination(path);
            if (_wcsicmp(destination.extension().c_str(), L".vctdraft") != 0)
                throw std::runtime_error("Save the draft with the .vctdraft extension.");
            const auto draft = MakeDraft(timeline_);
            jp::WriteMovieFile(destination, draft, true);
            draftPath_ = std::move(destination);
            timeline_.rerecords = draft.rerecords;
            dirty_ = false;
            UpdateSummary();
            SetWindowTextW(status_, ui::Text(L"Draft saved. Copy a preview or verify command to run in PowerShell.", L"草稿已保存。可复制预览或校验命令，在 PowerShell 中运行。"));
        } catch (const std::exception& error) {
            FileError(error, ui::Text(L"Could not save draft", L"无法保存草稿"));
        }
    }

    void CopyRunCommand(bool preview) {
        if (dirty_ || draftPath_.empty())
            return;
        const auto frame = ListView_GetNextItem(list_, -1, LVNI_SELECTED) + 1;
        if (preview && !frame)
            return;
        auto command = L"& " + PowerShellQuote(BuildFolder().parent_path() / L"launch-jp.ps1") +
                       L" -Draft " + PowerShellQuote(draftPath_) + L" -FromRun " + PowerShellQuote(movieFolder_);
        if (preview)
            command += L" -PreviewFrame " + std::to_wstring(frame);
        SetWindowTextW(status_, CopyText(window_, command) ?
                          ui::Text(L"Command copied. Close Vice City, then paste it into PowerShell.", L"已复制命令。请关闭游戏，再将命令粘贴到 PowerShell 中。") :
                          ui::Text(L"Could not copy the command. Try again.", L"无法复制命令，请重试。"));
    }

    static bool ReadAxis(HWND edit, float& value) {
        wchar_t text[41]{};
        GetWindowTextW(edit, text, static_cast<int>(std::size(text)));
        wchar_t* end = nullptr;
        value = std::wcstof(text, &end);
        return end != text && !*end && std::isfinite(value);
    }

    void ApplyInputs() {
        if (jp::HasRetailReplay(timeline_.settings.adapterSchema))
            return;
        const auto index = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
        if (index < 0 || static_cast<std::size_t>(index) >= timeline_.frames.size() ||
            timeline_.frames.size() > jp::captureLimit)
            return;
        float x = 0, y = 0;
        if (!ReadAxis(mouseX_, x) || !ReadAxis(mouseY_, y)) {
            SetWindowTextW(status_, ui::Text(L"Enter a finite number in both mouse fields.", L"请在两个鼠标输入框中分别输入有效数字。"));
            return;
        }
        auto input = timeline_.frames[index].input;
        if (GetWindowTextLengthW(donor_)) {
            BOOL valid = FALSE;
            const auto source = GetDlgItemInt(window_, donorId, &valid, FALSE);
            if (!valid || !source || source > timeline_.frames.size()) {
                SetWindowTextW(status_, ui::Text(L"Enter an existing frame number to copy controls from.", L"请输入要复制操作的已有帧号。"));
                return;
            }
            const auto& donor = timeline_.frames[source - 1].input;
            input.keyboardNew = donor.keyboardNew;
            input.controllerNew = donor.controllerNew;
            input.mouseNew = donor.mouseNew;
        }
        jp::SetMouseAxes(input.mouseNew, x, y);
        if (jp::EditFrameInputs(timeline_.frames, static_cast<std::size_t>(index), input)) {
            dirty_ = true;
            UpdateSummary();
            ListView_RedrawItems(list_, index, (std::min)(index + 1, static_cast<int>(timeline_.frames.size()) - 1));
            ShowSelection();
            SetWindowTextW(status_, ui::Text(L"Frame updated. Save draft to replay your changes.", L"已更新此帧。保存草稿后可回放修改。"));
        } else {
            SetWindowTextW(status_, ui::Text(L"Frame input is unchanged.", L"此帧输入未更改。"));
        }
    }

    void Select(int index) {
        const auto selected = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
        if (selected >= 0 && selected != index)
            ListView_SetItemState(list_, selected, 0, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_SetItemState(list_, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(list_, index, FALSE);
        SetFocus(list_);
        ShowSelection();
    }

    void ShowSelection() {
        const auto index = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
        if (index < 0 || static_cast<std::size_t>(index) >= timeline_.frames.size())
            return;
        const auto number = std::to_wstring(index + 1);
        const auto& frame = timeline_.frames[index];
        const auto& mouse = frame.input.mouseNew;
        SetWindowTextW(detailTitle_, (ui::Text(L"Frame ", L"帧 ") + number + L" · " +
            ui::MovieTime(static_cast<unsigned>(index + 1))).c_str());
        SetWindowTextW(goFrame_, number.c_str());
        SetWindowTextW(mouseX_, jp::MouseAxisText(jp::MouseAxis(mouse, jp::mouseXOffset)).c_str());
        SetWindowTextW(mouseY_, jp::MouseAxisText(jp::MouseAxis(mouse, jp::mouseYOffset)).c_str());
        SetWindowTextW(donor_, L"");
        SetWindowTextW(details_, FrameDetails(frame).c_str());
    }

    LRESULT Message(UINT message, WPARAM wParam, LPARAM lParam) {
        switch (message) {
        case WM_CREATE: return Init() ? 0 : -1;
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED)
                Layout(LOWORD(lParam), HIWORD(lParam));
            return 0;
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
            info->ptMinTrackSize = {740, 540};
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(window_, &paint);
            RECT top{};
            GetClientRect(window_, &top);
            top.bottom = headerHeight;
            FillRect(dc, &top, headerBrush_);
            EndPaint(window_, &paint);
            return 0;
        }
        case WM_CTLCOLORSTATIC: {
            const auto label = reinterpret_cast<HWND>(lParam);
            if (label == title_ || label == movieName_) {
                const auto dc = reinterpret_cast<HDC>(wParam);
                SetTextColor(dc, label == title_ ? titleColor : subtitleColor);
                SetBkColor(dc, headerColor);
                return reinterpret_cast<LRESULT>(headerBrush_);
            }
            break;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == openId) {
                OpenDialog();
            } else if (LOWORD(wParam) == goId) {
                BOOL valid = FALSE;
                const auto frame = GetDlgItemInt(window_, goFrameId, &valid, FALSE);
                if (valid && frame > 0 && frame <= timeline_.frames.size())
                    Select(static_cast<int>(frame) - 1);
                else
                    MessageBeep(MB_ICONEXCLAMATION);
            } else if (LOWORD(wParam) == applyId) {
                ApplyInputs();
            } else if (LOWORD(wParam) == saveId) {
                SaveDraft();
            } else if (LOWORD(wParam) == previewId || LOWORD(wParam) == verifyId) {
                CopyRunCommand(LOWORD(wParam) == previewId);
            }
            return 0;
        case WM_NOTIFY: {
            const auto* header = reinterpret_cast<const NMHDR*>(lParam);
            if (header->hwndFrom != list_)
                return 0;
            if (header->code == LVN_GETDISPINFOW) {
                auto& item = reinterpret_cast<NMLVDISPINFOW*>(lParam)->item;
                if ((item.mask & LVIF_TEXT) && item.pszText && item.cchTextMax > 0) {
                    const auto text = RowText(item.iItem, item.iSubItem);
                    wcsncpy_s(item.pszText, static_cast<std::size_t>(item.cchTextMax), text.c_str(), _TRUNCATE);
                }
            } else if (header->code == LVN_ITEMCHANGED) {
                const auto* change = reinterpret_cast<const NMLISTVIEW*>(lParam);
                if ((change->uNewState ^ change->uOldState) & LVIS_SELECTED)
                    ShowSelection();
            }
            return 0;
        }
        case WM_CLOSE:
            if (ConfirmDiscard())
                DestroyWindow(window_);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(window_, message, wParam, lParam);
    }
};
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show) {
    INITCOMMONCONTROLSEX controls{sizeof controls, ICC_LISTVIEW_CLASSES};
    if (!InitCommonControlsEx(&controls))
        return 1;
    WNDCLASSW type{};
    type.hInstance = instance;
    type.lpfnWndProc = Inspector::WindowProc;
    type.lpszClassName = windowClass;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    if (!RegisterClassW(&type))
        return 1;
    Inspector view;
    const HWND window = CreateWindowExW(0, windowClass, ui::Text(L"Vice City TAS Timeline", L"《罪恶都市》TAS 录像检查器"), WS_OVERLAPPEDWINDOW,
                                        CW_USEDEFAULT, CW_USEDEFAULT, 945, 730, nullptr, nullptr, instance, &view);
    if (!window)
        return 1;
    ShowWindow(window, show);
    int count = 0;
    auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    const auto path = arguments && count > 1 ? std::filesystem::path(arguments[1]) : LatestMovie();
    if (arguments)
        LocalFree(arguments);
    view.Open(path);
    MSG message{};
    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == WM_KEYDOWN && message.wParam == VK_RETURN) {
            switch (GetDlgCtrlID(message.hwnd)) {
            case goFrameId:
                SendMessageW(window, WM_COMMAND, goId, 0);
                continue;
            case mouseXId: case mouseYId: case donorId:
                SendMessageW(window, WM_COMMAND, applyId, 0);
                continue;
            }
        }
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    return static_cast<int>(message.wParam);
}
