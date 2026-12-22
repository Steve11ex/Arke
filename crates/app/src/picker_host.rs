//! In-process native file picker host for global Windhawk integration.
//!
//! Listens on a per-session local Named Pipe (`\\.\pipe\ArkeFilePickerHost_S<session>`) inside
//! the resident `arke.exe` process and opens a native GPUI Arke Picker window for each request.

use std::path::PathBuf;

use gpui::App;

use crate::explorer::Services;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PickMode {
    Open = 0,
    Save = 1,
    Folder = 2,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum PickStatus {
    Selected = 0,
    Cancelled = 1,
    Failed = 2,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct FilterPair {
    pub(crate) label: String,
    pub(crate) spec: String,
}

#[derive(Clone, Debug)]
pub(crate) struct PickRequest {
    pub(crate) owner_hwnd: u64,
    pub(crate) mode: PickMode,
    pub(crate) multi: bool,
    pub(crate) overwrite_prompt: bool,
    pub(crate) title: String,
    pub(crate) initial_dir: PathBuf,
    pub(crate) initial_file_name: String,
    pub(crate) default_ext: String,
    pub(crate) ok_label: String,
    pub(crate) filters: Vec<FilterPair>,
    pub(crate) filter_index: u32,
}

#[derive(Clone, Debug)]
pub(crate) struct PickResponse {
    pub(crate) status: PickStatus,
    pub(crate) filter_index: u32,
    pub(crate) paths: Vec<PathBuf>,
}

impl PickResponse {
    pub(crate) const fn cancelled(filter_index: u32) -> Self {
        Self {
            status: PickStatus::Cancelled,
            filter_index,
            paths: Vec::new(),
        }
    }

    pub(crate) const fn failed() -> Self {
        Self {
            status: PickStatus::Failed,
            filter_index: 1,
            paths: Vec::new(),
        }
    }
}

struct PendingPick {
    req: PickRequest,
    reply: flume::Sender<PickResponse>,
}

/// Starts the per-session Named Pipe picker host inside the resident Arke process.
#[cfg(windows)]
pub(crate) fn start(cx: &mut App, services: &Services) {
    let (tx, rx) = flume::unbounded::<PendingPick>();
    let services = services.clone();
    cx.spawn(async move |cx| {
        while let Ok(pending) = rx.recv_async().await {
            cx.update(|cx| {
                let opened = crate::app_windows::open_picker_window(
                    cx,
                    &services,
                    pending.req,
                    pending.reply.clone(),
                );
                if !opened {
                    let _ = pending.reply.send(PickResponse::failed());
                }
            });
        }
    })
    .detach();

    let _ = std::thread::Builder::new()
        .name("arke-picker-pipe".into())
        .spawn(move || serve_pipe_loop(tx));
}

#[cfg(not(windows))]
pub(crate) fn start(_cx: &mut App, _services: &Services) {}

#[cfg(windows)]
fn read_exact_pipe(handle: windows::Win32::Foundation::HANDLE, buf: &mut [u8]) -> bool {
    use windows::Win32::Storage::FileSystem::ReadFile;
    let mut off = 0usize;
    while off < buf.len() {
        let mut got = 0u32;
        // SAFETY: Valid pipe handle and writable slice; `got` is a valid out pointer.
        let ok =
            unsafe { ReadFile(handle, Some(&mut buf[off..]), Some(&raw mut got), None).is_ok() };
        if !ok || got == 0 {
            return false;
        }
        off += got as usize;
    }
    true
}

#[cfg(windows)]
fn read_frame_pipe(handle: windows::Win32::Foundation::HANDLE) -> Option<Vec<u8>> {
    let mut len_buf = [0u8; 4];
    if !read_exact_pipe(handle, &mut len_buf) {
        return None;
    }
    let len = u32::from_le_bytes(len_buf) as usize;
    if len > 8 * 1024 * 1024 {
        return None;
    }
    let mut payload = vec![0u8; len];
    if len > 0 && !read_exact_pipe(handle, &mut payload) {
        return None;
    }
    Some(payload)
}

#[cfg(windows)]
fn write_exact_pipe(handle: windows::Win32::Foundation::HANDLE, buf: &[u8]) -> bool {
    use windows::Win32::Storage::FileSystem::WriteFile;
    let mut off = 0usize;
    while off < buf.len() {
        let mut sent = 0u32;
        // SAFETY: Valid pipe handle and readable slice; `sent` is a valid out pointer.
        let ok = unsafe { WriteFile(handle, Some(&buf[off..]), Some(&raw mut sent), None).is_ok() };
        if !ok || sent == 0 {
            return false;
        }
        off += sent as usize;
    }
    true
}

#[cfg(windows)]
fn write_frame_pipe(handle: windows::Win32::Foundation::HANDLE, payload: &[u8]) -> bool {
    let Ok(len) = u32::try_from(payload.len()) else {
        return false;
    };
    write_exact_pipe(handle, &len.to_le_bytes()) && write_exact_pipe(handle, payload)
}

#[cfg(windows)]
fn handle_pipe_client(raw_handle: usize, ui_tx: &flume::Sender<PendingPick>) {
    use windows::Win32::Foundation::{CloseHandle, HANDLE};
    use windows::Win32::Storage::FileSystem::FlushFileBuffers;
    use windows::Win32::System::Pipes::DisconnectNamedPipe;

    let handle = HANDLE(raw_handle as *mut core::ffi::c_void);
    let resp = if let Some(frame) = read_frame_pipe(handle)
        && let Some(req) = deserialize_request(&frame)
    {
        let (reply_tx, reply_rx) = flume::bounded::<PickResponse>(1);
        if ui_tx
            .send(PendingPick {
                req,
                reply: reply_tx,
            })
            .is_ok()
        {
            reply_rx
                .recv()
                .unwrap_or_else(|_| PickResponse::cancelled(1))
        } else {
            PickResponse::failed()
        }
    } else {
        PickResponse::failed()
    };

    let encoded = serialize_response(&resp);
    let _ = write_frame_pipe(handle, &encoded);
    // SAFETY: Owned connected pipe handle.
    let _ = unsafe { FlushFileBuffers(handle) };
    // SAFETY: Owned connected pipe handle.
    let _ = unsafe { DisconnectNamedPipe(handle) };
    // SAFETY: Owned pipe handle; closed once here.
    let _ = unsafe { CloseHandle(handle) };
}

#[cfg(windows)]
fn serve_pipe_loop(ui_tx: flume::Sender<PendingPick>) {
    use windows::Win32::Foundation::{CloseHandle, ERROR_PIPE_CONNECTED, GetLastError};
    use windows::Win32::Storage::FileSystem::PIPE_ACCESS_DUPLEX;
    use windows::Win32::System::Pipes::{
        ConnectNamedPipe, CreateNamedPipeW, PIPE_READMODE_BYTE, PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_TYPE_BYTE, PIPE_UNLIMITED_INSTANCES, PIPE_WAIT,
    };
    use windows::Win32::System::RemoteDesktop::ProcessIdToSessionId;
    use windows::Win32::System::Threading::GetCurrentProcessId;
    use windows::core::PCWSTR;

    // SAFETY: GetCurrentProcessId has no preconditions.
    let pid = unsafe { GetCurrentProcessId() };
    let mut session = 0u32;
    // SAFETY: `session` is a valid out pointer.
    let _ = unsafe { ProcessIdToSessionId(pid, &raw mut session) };
    let pipe_name: Vec<u16> = format!("\\\\.\\pipe\\ArkeFilePickerHost_S{session}\0")
        .encode_utf16()
        .collect();

    loop {
        // SAFETY: `pipe_name` is NUL-terminated UTF-16.
        let pipe = unsafe {
            CreateNamedPipeW(
                PCWSTR(pipe_name.as_ptr()),
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                65536,
                65536,
                0,
                None,
            )
        };
        if pipe.is_invalid() {
            std::thread::sleep(std::time::Duration::from_millis(300));
            continue;
        }

        // SAFETY: Valid pipe handle created above.
        let connect_res = unsafe { ConnectNamedPipe(pipe, None) };
        let connected = match connect_res {
            Ok(()) => true,
            Err(_) => {
                // SAFETY: GetLastError reads thread-local last error.
                unsafe { GetLastError() == ERROR_PIPE_CONNECTED }
            }
        };

        if connected {
            let ui_tx = ui_tx.clone();
            let raw = pipe.0 as usize;
            let _ = std::thread::Builder::new()
                .name("arke-picker-client".into())
                .spawn(move || handle_pipe_client(raw, &ui_tx));
        } else {
            // SAFETY: Valid pipe handle not handed off.
            let _ = unsafe { CloseHandle(pipe) };
        }
    }
}

fn read_u32(data: &[u8], off: &mut usize) -> Option<u32> {
    let bytes: [u8; 4] = data.get(*off..*off + 4)?.try_into().ok()?;
    *off += 4;
    Some(u32::from_le_bytes(bytes))
}

fn read_u64(data: &[u8], off: &mut usize) -> Option<u64> {
    let bytes: [u8; 8] = data.get(*off..*off + 8)?.try_into().ok()?;
    *off += 8;
    Some(u64::from_le_bytes(bytes))
}

fn read_wstr(data: &[u8], off: &mut usize) -> Option<String> {
    let len = read_u32(data, off)? as usize;
    if len > 65536 {
        return None;
    }
    let byte_len = len.checked_mul(2)?;
    let slice = data.get(*off..*off + byte_len)?;
    *off += byte_len;
    let units: Vec<u16> = slice
        .as_chunks::<2>()
        .0
        .iter()
        .map(|&c| u16::from_le_bytes(c))
        .collect();
    Some(String::from_utf16_lossy(&units))
}

fn write_u32(buf: &mut Vec<u8>, v: u32) {
    buf.extend_from_slice(&v.to_le_bytes());
}

fn write_wstr(buf: &mut Vec<u8>, s: &str) {
    let units: Vec<u16> = s.encode_utf16().collect();
    if let Ok(len) = u32::try_from(units.len()) {
        write_u32(buf, len);
        for u in units {
            buf.extend_from_slice(&u.to_le_bytes());
        }
    } else {
        write_u32(buf, 0);
    }
}

fn deserialize_request(data: &[u8]) -> Option<PickRequest> {
    let mut off = 0usize;
    let owner_hwnd = read_u64(data, &mut off)?;
    let mode_raw = read_u32(data, &mut off)?;
    let flags = read_u32(data, &mut off)?;
    let title = read_wstr(data, &mut off)?;
    let initial_dir = PathBuf::from(read_wstr(data, &mut off)?);
    let initial_file_name = read_wstr(data, &mut off)?;
    let default_ext = read_wstr(data, &mut off)?;
    let ok_label = read_wstr(data, &mut off)?;
    let filter_index = read_u32(data, &mut off)?;
    let count = read_u32(data, &mut off)?;
    if count > 256 {
        return None;
    }
    let mut filters = Vec::with_capacity(count as usize);
    for _ in 0..count {
        let label = read_wstr(data, &mut off)?;
        let spec = read_wstr(data, &mut off)?;
        filters.push(FilterPair { label, spec });
    }
    let mode = match mode_raw {
        1 => PickMode::Save,
        2 => PickMode::Folder,
        _ => PickMode::Open,
    };
    Some(PickRequest {
        owner_hwnd,
        mode,
        multi: (flags & 1) != 0,
        overwrite_prompt: (flags & 2) != 0,
        title,
        initial_dir,
        initial_file_name,
        default_ext,
        ok_label,
        filters,
        filter_index: filter_index.max(1),
    })
}

fn serialize_response(resp: &PickResponse) -> Vec<u8> {
    let mut buf = Vec::new();
    write_u32(&mut buf, resp.status as u32);
    write_u32(&mut buf, resp.filter_index);
    let count = u32::try_from(resp.paths.len()).unwrap_or(u32::MAX);
    write_u32(&mut buf, count);
    for p in &resp.paths {
        write_wstr(&mut buf, &p.to_string_lossy());
    }
    buf
}
