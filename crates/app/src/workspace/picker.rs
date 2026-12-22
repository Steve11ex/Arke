//! Native GPUI file picker footer & behavior embedded directly inside a `Workspace` window.
//!
//! Renders with Arke's own design system (`theme`, `components::field`, `components::Button`)
//! right below the file list, reading the active pane's folder & selection directly in-memory
//! with zero polling or IPC overhead.

use std::path::{Path, PathBuf};

use gpui::{
    AnyElement, Context, Entity, Focusable as _, MouseButton, MouseDownEvent, SharedString,
    Subscription, Window, div, prelude::*, px,
};

use super::Workspace;
use crate::components::{self, Button, ButtonSize, ButtonVariant};
use crate::picker_host::{FilterPair, PickMode, PickRequest, PickResponse, PickStatus};
use crate::text_input::{InputEvent, TextInput};
use crate::theme::{self, UiFont as _};

pub(crate) struct PickerState {
    pub(crate) req: PickRequest,
    reply: Option<flume::Sender<PickResponse>>,
    name_input: Entity<TextInput>,
    _input_sub: Subscription,
    active_filter: usize, // 0-based
    filter_menu_open: bool,
    user_edited: bool,
    last_selection: Vec<PathBuf>,
    last_folder: Option<PathBuf>,
    overwrite_confirm: Option<PathBuf>,
    error_note: Option<String>,
}

impl Drop for PickerState {
    fn drop(&mut self) {
        if let Some(tx) = self.reply.take() {
            let idx = (self.active_filter + 1) as u32;
            let _ = tx.send(PickResponse::cancelled(idx));
        }
        restore_owner_foreground(self.req.owner_hwnd);
    }
}

#[cfg(windows)]
fn restore_owner_foreground(owner_hwnd: u64) {
    use windows::Win32::Foundation::HWND;
    use windows::Win32::UI::WindowsAndMessaging::{IsWindow, SetForegroundWindow};

    if owner_hwnd == 0 {
        return;
    }
    let hwnd = HWND(owner_hwnd as usize as *mut core::ffi::c_void);
    // SAFETY: IsWindow safely validates any HWND value.
    let valid = unsafe { IsWindow(Some(hwnd)).as_bool() };
    if valid {
        // SAFETY: Validated HWND above.
        let _ = unsafe { SetForegroundWindow(hwnd) };
    }
}

#[cfg(not(windows))]
fn restore_owner_foreground(_owner_hwnd: u64) {}

impl PickerState {
    pub(crate) fn new(
        req: PickRequest,
        reply: flume::Sender<PickResponse>,
        window: &mut Window,
        cx: &mut Context<Workspace>,
    ) -> Self {
        let initial_name = req.initial_file_name.clone();
        let placeholder = match req.mode {
            PickMode::Folder => "文件夹路径",
            PickMode::Save => "输入保存的文件名",
            PickMode::Open => "选择或输入文件名",
        };
        let name_input = cx.new(|cx| {
            let mut input = TextInput::new(placeholder, cx);
            if !initial_name.is_empty() {
                input.set_text(&initial_name, cx);
            }
            input
        });
        let sub = cx.subscribe_in(
            &name_input,
            window,
            |ws: &mut Workspace, _, ev: &InputEvent, window, cx| match ev {
                InputEvent::Changed => {
                    if let Some(p) = &mut ws.picker {
                        p.user_edited = true;
                        p.overwrite_confirm = None;
                        p.error_note = None;
                    }
                    cx.notify();
                }
                InputEvent::Confirm => {
                    ws.picker_commit(window, cx);
                }
                InputEvent::Cancel => {
                    ws.picker_cancel(window, cx);
                }
            },
        );
        let filter_count = req.filters.len();
        let active_filter = if filter_count > 0 {
            ((req.filter_index.saturating_sub(1)) as usize).min(filter_count - 1)
        } else {
            0
        };
        let user_edited = !initial_name.is_empty();
        Self {
            req,
            reply: Some(reply),
            name_input,
            _input_sub: sub,
            active_filter,
            filter_menu_open: false,
            user_edited,
            last_selection: Vec::new(),
            last_folder: None,
            overwrite_confirm: None,
            error_note: None,
        }
    }

    fn active_filter_spec(&self) -> &str {
        self.req
            .filters
            .get(self.active_filter)
            .map_or("*.*", |f| f.spec.as_str())
    }

    fn active_filter_label(&self) -> String {
        match self.req.filters.get(self.active_filter) {
            Some(f) => format_filter_display(f),
            None => "所有文件 (*.*)".to_owned(),
        }
    }
}

fn format_filter_display(f: &FilterPair) -> String {
    if f.label.is_empty() {
        f.spec.clone()
    } else if f.label.contains('(') || f.spec.is_empty() {
        f.label.clone()
    } else {
        format!("{} ({})", f.label, f.spec)
    }
}

fn matches_filter_spec(path: &Path, spec: &str) -> bool {
    let trimmed = spec.trim();
    if trimmed.is_empty() || trimmed == "*" || trimmed == "*.*" || trimmed.contains("*.*") {
        return true;
    }
    let Some(ext) = path.extension().and_then(|e| e.to_str()) else {
        return false;
    };
    for raw in trimmed.split([';', ',', ' ']) {
        let tok = raw.trim();
        if tok.is_empty() {
            continue;
        }
        if tok == "*" || tok == "*.*" || tok == ".*" {
            return true;
        }
        let wanted = tok.trim_start_matches('*').trim_start_matches('.');
        if !wanted.is_empty() && ext.eq_ignore_ascii_case(wanted) {
            return true;
        }
    }
    false
}

fn first_ext_from_spec(spec: &str) -> Option<String> {
    for raw in spec.split([';', ',', ' ']) {
        let tok = raw.trim();
        if tok.is_empty() || tok == "*" || tok == "*.*" || tok == ".*" {
            continue;
        }
        let ext = tok.trim_start_matches('*').trim_start_matches('.');
        if !ext.is_empty() {
            return Some(ext.to_owned());
        }
    }
    None
}

impl Workspace {
    /// Attaches a picker session to this workspace window.
    pub(crate) fn enable_picker(
        &mut self,
        req: PickRequest,
        reply: flume::Sender<PickResponse>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let state = PickerState::new(req, reply, window, cx);
        let save_mode = state.req.mode == PickMode::Save;
        let name_input = state.name_input.clone();
        self.picker = Some(state);
        for tab in &self.tabs {
            for pane in &tab.panes {
                pane.view.update(cx, |e, _| e.picker_mode = Some(()));
            }
        }
        if save_mode {
            let handle = name_input.focus_handle(cx);
            window.focus(&handle, cx);
        }
        cx.notify();
    }

    pub(crate) const fn is_picker(&self) -> bool {
        self.picker.is_some()
    }

    pub(super) fn picker_window_title(&self) -> Option<String> {
        let p = self.picker.as_ref()?;
        if !p.req.title.is_empty() {
            return Some(format!("{} - Arke", p.req.title));
        }
        let kind = match p.req.mode {
            PickMode::Save => "另存为",
            PickMode::Folder => "选择文件夹",
            PickMode::Open if p.req.multi => "选择文件（可多选）",
            PickMode::Open => "选择文件",
        };
        Some(format!("{kind} - Arke"))
    }

    /// Reads the active pane's current folder & selected paths directly from memory.
    fn read_active_pane_selection(&self, cx: &gpui::App) -> (Option<PathBuf>, Vec<PathBuf>) {
        let explorer = self.active_view().read(cx);
        let folder = explorer.display_path().map(Path::to_path_buf);
        let mut paths = Vec::new();
        if explorer.search.mode {
            for (path, _) in explorer.selected_hits() {
                paths.push(path);
            }
        } else if let Some(model) = explorer.model.as_ref()
            && !explorer.selection.is_empty()
        {
            for entry in model.entries.iter() {
                if explorer.selection.contains(&entry.name) {
                    paths.push(model.path.join(&*entry.name));
                }
            }
        }
        (folder, paths)
    }

    /// Syncs the native picker footer with the active pane's live selection (zero polling).
    pub(super) fn sync_picker_state(&mut self, cx: &mut Context<Self>) {
        if self.picker.is_none() {
            return;
        }
        let (folder, selection) = self.read_active_pane_selection(cx);
        let Some(p) = &mut self.picker else {
            return;
        };
        let sel_changed = selection != p.last_selection;
        let folder_changed = folder != p.last_folder;
        if !sel_changed && !folder_changed {
            return;
        }
        p.last_selection.clone_from(&selection);
        p.last_folder.clone_from(&folder);
        if sel_changed {
            p.overwrite_confirm = None;
            p.error_note = None;
        }

        match p.req.mode {
            PickMode::Folder => {
                if !p.user_edited {
                    let chosen = if selection.len() == 1 && selection[0].is_dir() {
                        Some(selection[0].clone())
                    } else {
                        folder
                    };
                    if let Some(dir) = chosen {
                        let text = dir.to_string_lossy().into_owned();
                        p.name_input.update(cx, |i, cx| i.set_text(&text, cx));
                    }
                }
            }
            PickMode::Save => {
                if sel_changed
                    && selection.len() == 1
                    && selection[0].is_file()
                    && let Some(name) = selection[0].file_name().and_then(|n| n.to_str())
                {
                    p.user_edited = false;
                    p.name_input.update(cx, |i, cx| i.set_text(name, cx));
                }
            }
            PickMode::Open => {
                if sel_changed {
                    p.user_edited = false;
                    let files: Vec<&PathBuf> = selection.iter().filter(|s| s.is_file()).collect();
                    let text = if files.is_empty() {
                        String::new()
                    } else if files.len() == 1 {
                        files[0]
                            .file_name()
                            .map_or_default(|n| n.to_string_lossy().into_owned())
                    } else {
                        files
                            .iter()
                            .filter_map(|f| {
                                f.file_name()
                                    .map(|n| format!("\"{}\"", n.to_string_lossy()))
                            })
                            .collect::<Vec<_>>()
                            .join(" ")
                    };
                    p.name_input.update(cx, |i, cx| i.set_text(&text, cx));
                }
            }
        }
    }

    /// Called when the user double-clicks or presses Enter on file(s) inside a Picker window.
    pub(super) fn on_picker_activate(
        &mut self,
        paths: &[PathBuf],
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        let Some(p) = &mut self.picker else {
            return;
        };
        if paths.is_empty() {
            return;
        }
        match p.req.mode {
            PickMode::Open => {
                let spec = p.active_filter_spec().to_owned();
                let mut valid: Vec<PathBuf> = paths
                    .iter()
                    .filter(|f| f.is_file() && matches_filter_spec(f, &spec))
                    .cloned()
                    .collect();
                if valid.is_empty() {
                    p.error_note = Some("所选文件与当前文件类型不匹配".to_owned());
                    cx.notify();
                    return;
                }
                if !p.req.multi {
                    valid.truncate(1);
                }
                self.picker_finish(PickStatus::Selected, valid, window, cx);
            }
            PickMode::Save => {
                if let Some(first) = paths.first()
                    && let Some(name) = first.file_name().and_then(|n| n.to_str())
                {
                    p.name_input.update(cx, |i, cx| i.set_text(name, cx));
                    self.picker_commit(window, cx);
                }
            }
            PickMode::Folder => {}
        }
    }

    pub(crate) fn picker_cancel(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        self.picker_finish(PickStatus::Cancelled, Vec::new(), window, cx);
    }

    #[expect(
        clippy::too_many_lines,
        reason = "handles Open, Save, and Folder commit rules in one place"
    )]
    pub(crate) fn picker_commit(&mut self, window: &mut Window, cx: &mut Context<Self>) {
        let (folder, selection) = self.read_active_pane_selection(cx);
        let Some(p) = &mut self.picker else {
            return;
        };
        let typed = p.name_input.read(cx).text().trim().to_owned();
        let spec = p.active_filter_spec().to_owned();

        match p.req.mode {
            PickMode::Folder => {
                let candidate = if !typed.is_empty() {
                    PathBuf::from(typed.trim_matches('"'))
                } else if selection.len() == 1 && selection[0].is_dir() {
                    selection[0].clone()
                } else if let Some(dir) = folder {
                    dir
                } else {
                    p.error_note = Some("请先打开或选择一个文件夹".to_owned());
                    cx.notify();
                    return;
                };
                if !candidate.is_dir() {
                    p.error_note = Some("目标文件夹不存在".to_owned());
                    cx.notify();
                    return;
                }
                self.picker_finish(PickStatus::Selected, vec![candidate], window, cx);
            }
            PickMode::Save => {
                // If already confirming overwrite of the same path, proceed!
                if let Some(confirmed) = p.overwrite_confirm.take() {
                    self.picker_finish(PickStatus::Selected, vec![confirmed], window, cx);
                    return;
                }
                let raw = typed.trim_matches('"');
                if raw.is_empty() {
                    p.error_note = Some("请输入文件名".to_owned());
                    cx.notify();
                    return;
                }
                let mut full = PathBuf::from(raw);
                if !full.is_absolute() {
                    let Some(dir) = folder else {
                        p.error_note = Some("请先进入目标文件夹".to_owned());
                        cx.notify();
                        return;
                    };
                    full = dir.join(raw);
                }
                if full.extension().is_none() {
                    let ext = first_ext_from_spec(&spec).or_else(|| {
                        let d = p.req.default_ext.trim().trim_start_matches('.');
                        (!d.is_empty()).then(|| d.to_owned())
                    });
                    if let Some(ext) = ext {
                        full.set_extension(ext);
                    }
                }
                if !full.parent().is_some_and(Path::is_dir) {
                    p.error_note = Some("目标文件夹不存在".to_owned());
                    cx.notify();
                    return;
                }
                if p.req.overwrite_prompt && full.exists() {
                    p.overwrite_confirm = Some(full);
                    cx.notify();
                    return;
                }
                self.picker_finish(PickStatus::Selected, vec![full], window, cx);
            }
            PickMode::Open => {
                let mut chosen: Vec<PathBuf> = Vec::new();
                if !p.user_edited {
                    chosen.extend(selection.into_iter().filter(|s| s.is_file()));
                } else if !typed.is_empty() {
                    let clean = typed.trim_matches('"');
                    let candidate = {
                        let pb = PathBuf::from(clean);
                        if pb.is_absolute() {
                            pb
                        } else if let Some(dir) = folder {
                            dir.join(clean)
                        } else {
                            pb
                        }
                    };
                    if candidate.is_dir() {
                        self.active_view().update(cx, |e, cx| {
                            e.navigate(candidate, arke_core::NavKind::New, cx);
                        });
                        if let Some(p) = &mut self.picker {
                            p.user_edited = false;
                            p.name_input.update(cx, |i, cx| i.set_text("", cx));
                        }
                        return;
                    }
                    if candidate.is_file() {
                        chosen.push(candidate);
                    }
                }
                if chosen.is_empty() {
                    p.error_note = Some("请在上方单击选择文件".to_owned());
                    cx.notify();
                    return;
                }
                if !p.req.multi && chosen.len() > 1 {
                    p.error_note = Some("当前仅支持选择单个文件".to_owned());
                    cx.notify();
                    return;
                }
                if !chosen.iter().all(|f| matches_filter_spec(f, &spec)) {
                    p.error_note = Some("所选文件类型与当前筛选不匹配".to_owned());
                    cx.notify();
                    return;
                }
                self.picker_finish(PickStatus::Selected, chosen, window, cx);
            }
        }
    }

    fn picker_finish(
        &mut self,
        status: PickStatus,
        paths: Vec<PathBuf>,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) {
        if let Some(p) = &mut self.picker {
            let filter_index = (p.active_filter + 1) as u32;
            if let Some(tx) = p.reply.take() {
                let _ = tx.send(PickResponse {
                    status,
                    filter_index,
                    paths,
                });
            }
            restore_owner_foreground(p.req.owner_hwnd);
        }
        window.remove_window();
        cx.notify();
    }

    /// Renders Arke's native GPUI file picker footer integrated directly into the window.
    #[expect(
        clippy::too_many_lines,
        reason = "the picker footer's GPUI element tree reads top to bottom"
    )]
    pub(super) fn render_picker_bar(
        &self,
        window: &mut Window,
        cx: &mut Context<Self>,
    ) -> Option<AnyElement> {
        let p = self.picker.as_ref()?;
        let is_folder = p.req.mode == PickMode::Folder;
        let is_save = p.req.mode == PickMode::Save;

        let ok_label: SharedString = if !p.req.ok_label.is_empty() {
            p.req.ok_label.clone().into()
        } else if p.overwrite_confirm.is_some() {
            "确认替换".into()
        } else {
            match p.req.mode {
                PickMode::Save => "保存".into(),
                PickMode::Folder => "选择文件夹".into(),
                PickMode::Open => "打开".into(),
            }
        };

        let status_text: SharedString = if let Some(path) = &p.overwrite_confirm {
            let name = path
                .file_name()
                .map_or_default(|n| n.to_string_lossy().into_owned());
            format!("“{name}”已存在，再次点击确认替换").into()
        } else if let Some(err) = &p.error_note {
            err.clone().into()
        } else if is_folder {
            "在上方浏览或单击文件夹后点「选择文件夹」".into()
        } else if is_save {
            "在上方进入目标目录并确认文件名".into()
        } else if p.last_selection.is_empty() {
            if p.req.multi {
                "单击或 Ctrl / Shift 多选文件，双击直接打开".into()
            } else {
                "单击选择文件，双击直接打开".into()
            }
        } else {
            format!("已选 {} 项", p.last_selection.len()).into()
        };

        let has_warning = p.overwrite_confirm.is_some() || p.error_note.is_some();
        let filter_label: SharedString = p.active_filter_label().into();
        let filter_menu = (p.filter_menu_open && !p.req.filters.is_empty()).then(|| {
            let items = p.req.filters.iter().enumerate().map(|(ix, f)| {
                let active = ix == p.active_filter;
                let text: SharedString = format_filter_display(f).into();
                div()
                    .id(("picker-filter-opt", ix))
                    .px(theme::s_12())
                    .py(theme::s_6())
                    .rounded(theme::r_4())
                    .cursor_pointer()
                    .when(active, |d| d.bg(theme::wash_strong()))
                    .hover(|s| s.bg(theme::wash()))
                    .text_color(theme::text())
                    .text_size(theme::fs_13())
                    .child(text)
                    .on_mouse_down(
                        MouseButton::Left,
                        cx.listener(move |this, _: &MouseDownEvent, _, cx| {
                            if let Some(st) = &mut this.picker {
                                st.active_filter = ix;
                                st.filter_menu_open = false;
                                st.error_note = None;
                            }
                            cx.notify();
                        }),
                    )
            });
            div()
                .id("picker-filter-popup")
                .occlude()
                .absolute()
                .bottom(px(46.))
                .left(px(92.))
                .min_w(px(280.))
                .max_w(px(480.))
                .p(theme::s_4())
                .rounded(theme::r_8())
                .border_1()
                .border_color(theme::line_strong())
                .bg(theme::overlay())
                .shadow(theme::elev_float())
                .flex()
                .flex_col()
                .gap(px(2.))
                .children(items)
        });

        if let Some(title) = self.picker_window_title() {
            window.set_window_title(&title);
        }
        let bar = div()
            .id("arke-picker-footer")
            .relative()
            .flex_none()
            .w_full()
            .px(theme::s_16())
            .py(theme::s_12())
            .bg(theme::surface())
            .border_t_1()
            .border_color(theme::line())
            .flex()
            .flex_col()
            .gap(theme::s_8())
            .ui_font()
            // Row 1: File name input + status cue
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(theme::s_12())
                    .child(
                        div()
                            .w(px(76.))
                            .flex_none()
                            .text_size(theme::fs_13())
                            .text_color(theme::text_muted())
                            .child(if is_folder { "文件夹:" } else { "文件名:" }),
                    )
                    .child(
                        components::field(&p.name_input, window, cx)
                            .flex_1()
                            .min_w_0(),
                    )
                    .child(
                        Button::new("picker-ok-btn", ok_label)
                            .variant(ButtonVariant::Primary)
                            .size(ButtonSize::Regular)
                            .min_w(px(96.))
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.picker_commit(window, cx);
                            })),
                    )
                    .child(
                        Button::new("picker-cancel-btn", "取消")
                            .variant(ButtonVariant::Standard)
                            .size(ButtonSize::Regular)
                            .min_w(px(80.))
                            .on_click(cx.listener(|this, _, window, cx| {
                                this.picker_cancel(window, cx);
                            })),
                    ),
            )
            // Row 2: File type dropdown (for Open/Save) + live status message
            .child(
                div()
                    .flex()
                    .items_center()
                    .gap(theme::s_12())
                    .when(!is_folder, |row| {
                        row.child(
                            div()
                                .w(px(76.))
                                .flex_none()
                                .text_size(theme::fs_13())
                                .text_color(theme::text_muted())
                                .child(if is_save { "保存类型:" } else { "文件类型:" }),
                        )
                        .child(
                            div()
                                .id("picker-filter-trigger")
                                .h(theme::h_ctl_sm())
                                .min_w(px(220.))
                                .max_w(px(360.))
                                .px(theme::s_12())
                                .rounded(theme::r_4())
                                .border_1()
                                .border_color(theme::line())
                                .bg(theme::wash())
                                .hover(|s| s.bg(theme::wash_strong()))
                                .cursor_pointer()
                                .flex()
                                .items_center()
                                .justify_between()
                                .gap(theme::s_8())
                                .text_size(theme::fs_13())
                                .text_color(theme::text())
                                .child(div().truncate().child(filter_label))
                                .child(div().text_color(theme::text_muted()).child("▾"))
                                .on_mouse_down(
                                    MouseButton::Left,
                                    cx.listener(|this, _: &MouseDownEvent, _, cx| {
                                        if let Some(st) = &mut this.picker {
                                            st.filter_menu_open = !st.filter_menu_open;
                                        }
                                        cx.notify();
                                    }),
                                ),
                        )
                    })
                    .child(
                        div()
                            .flex_1()
                            .min_w_0()
                            .truncate()
                            .text_size(theme::fs_12())
                            .text_color(if has_warning {
                                theme::signal()
                            } else {
                                theme::text_muted()
                            })
                            .child(status_text),
                    ),
            )
            .children(filter_menu);

        Some(bar.into_any_element())
    }
}
