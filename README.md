# Geany Copilot Plugin

Geany Copilot is an experimental plugin that brings AI-assisted coding workflows to the Geany editor. It mimics the core experience provided by the GitHub Copilot extensions by embedding an interactive chat panel, context-aware code generation helpers, and lightweight editing utilities directly inside Geany.

## Features

- **Dockable chat panel** with conversation history, compact prompt entry, and configurable system message for steering the assistant; designed to stay usable down to a 200 px sidebar width.
- **Selection-aware prompts**: send the current selection, document summary, or cursor context to the assistant in a single click.
- **Inline insertion utilities**: insert the last AI suggestion at the cursor or replace the current selection.
- **Google Gemini workflow**: talk directly to the Gemini REST API using your API key and preferred model variant.
- **Async networking** using Libsoup 3, with status reporting in the Geany message window.
- **Persistent settings** stored under Geany's plugin configuration directory.

> ⚠️ The plugin does not bundle or proxy any model. You must supply a Google Gemini API key and have the REST endpoint enabled for your project. See the [Gemini API docs](https://ai.google.dev/gemini-api/docs#rest) for details.

## Building

### Dependencies

- Geany development headers (`libgeany-dev` or `geany-devel` depending on the distribution)
- GTK 3 headers (pulled automatically with the Geany headers)
- Libsoup 3 (`libsoup-3.0-dev`)
- Json-GLib (`libjson-glib-dev`)
- A C11-capable compiler (GCC ≥ 8 or Clang ≥ 10)
- `pkg-config`

Install the dependencies on Debian/Ubuntu systems:

```fish
sudo apt install geany geany-plugin-dev libgtk-3-dev libsoup-3.0-dev libjson-glib-dev build-essential
```

### Build steps

```fish
make
```

The build produces `copilot.so` in the project root. To install it system-wide:

```fish
make install
```

By default the plugin installs into Geany's plugin directory reported by `pkg-config --variable=libdir geany`. Use `DESTDIR` to redirect the installation root, or override `LIBDIR` when invoking `make install`.

### Development tips

- Use `make clean` to remove intermediate objects.
- Set `V=1` when invoking `make` to print the full compiler and linker commands.
- Run Geany with `GEANY_DEBUG=1` to surface plugin log messages in the terminal.

## Configuration

Open Geany and enable the "Geany Copilot" plugin from *Tools → Plugin Manager*. Press the **Configure** button to set:

- **Endpoint URL**: Base REST endpoint for Gemini (defaults to `https://generativelanguage.googleapis.com/v1beta`).
- **API Key**: Required Gemini API key (kept locally in your config file).
- **Model**: Gemini model identifier, e.g. `gemini-1.5-flash`.
- **Temperature**: Sampling temperature (floating point, 0-2).
- **System Prompt**: Optional instruction prepended to every conversation.

The configuration is stored in:

```
~/.config/geany/plugins/geany-copilot/settings.ini
```

## Usage

- Open the chat panel from *Tools → Copilot Chat*.
- Type a prompt in the single-line input and press **Enter** (or click **Send**) to submit. Responses stream into the conversation view.
- Use the vertical action strip (Clear, Replace, Insert) beneath the prompt to reset the chat or apply AI-generated code at the cursor.
- Use the context toolbar to send the current selection, explain highlighted code, or request edits.
- When the assistant returns a code block, click **Insert** to drop it at the current cursor position or **Replace Selection** to overwrite highlighted text.

## Extending the integration

The plugin is intentionally designed for experimentation:

- Responses are stored as structured JSON, making it straightforward to add diff parsing or richer automation.
- The networking layer uses Libsoup's async API, so streaming support can be added by handling chunked transfers.
- Keybindings are registered through Geany's keybinding subsystem and can be extended or rebound by users.

## License

This project is licensed under the MIT License. See [LICENSE](LICENSE) for details.
