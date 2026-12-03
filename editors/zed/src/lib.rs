use zed_extension_api as zed;

struct WikaExtension;

impl zed::Extension for WikaExtension {
    fn new() -> Self {
        Self
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &zed::LanguageServerId,
        worktree: &zed::Worktree,
    ) -> zed::Result<zed::Command> {
        let command = worktree
            .which("wika")
            .ok_or_else(|| "wika is required on the project's PATH to run wika lsp".to_string())?;

        Ok(zed::Command {
            command,
            args: vec!["lsp".into()],
            env: worktree.shell_env(),
        })
    }
}

zed::register_extension!(WikaExtension);
