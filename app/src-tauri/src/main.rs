#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

// The window is a shell: everything the app does is in the C++ sidecar (malgrind-cli) and the TypeScript UI.
// tauri-plugin-shell owns the spawned sidecar child and cleans it up when RunEvent::Exit fires on window close.
fn main() {
    tauri::Builder::default()
        .plugin(tauri_plugin_shell::init())
        .plugin(tauri_plugin_dialog::init())
        .run(tauri::generate_context!())
        .expect("error while running malgrind");
}
