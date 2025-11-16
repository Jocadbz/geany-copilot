#include <geanyplugin.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <libsoup/soup.h>
#include <stdarg.h>
#include <string.h>

#define COPILOT_PLUGIN_MIN_API 225
#define COPILOT_PLUGIN_DISPLAY_NAME "Copilot"
#define COPILOT_CONFIG_DIR "geany-copilot"
#define COPILOT_CONFIG_FILE "settings.ini"
#define COPILOT_DEFAULT_MODEL "gemini-1.5-flash"
#define COPILOT_DEFAULT_SYSTEM_PROMPT "You are an AI pair-programmer integrated with the Geany text editor. Respond with clear, concise guidance."
#define COPILOT_GEMINI_DEFAULT_ENDPOINT "https://generativelanguage.googleapis.com/v1beta"
#define COPILOT_HTTP_USER_AGENT "Geany Copilot/0.1.0"

typedef struct
{
    gchar *endpoint;
    gchar *api_key;
    gchar *model;
    gdouble temperature;
    gchar *system_prompt;
} CopilotConfig;

typedef struct
{
    gchar *role;
    gchar *content;
} CopilotMessage;

static const gchar *copilot_default_endpoint(void)
{
    return COPILOT_GEMINI_DEFAULT_ENDPOINT;
}

static gchar *copilot_trim_trailing_slash(const gchar *value)
{
    if (!value)
        return g_strdup("");

    gsize len = strlen(value);
    while (len > 0 && value[len - 1] == '/')
        len--;

    return g_strndup(value, len);
}

typedef struct
{
    gchar *endpoint;
    GBytes *body;
    SoupSession *session;
} CopilotRequest;

typedef struct
{
    guint status;
    gchar *reason;
    GBytes *body;
} CopilotResponse;

typedef struct
{
    GeanyPlugin *plugin;
    GeanyData *geany_data;

    GtkWidget *panel;
    GtkTextView *chat_view;
    GtkTextBuffer *chat_buffer;
    GtkEntry *prompt_entry;
    GtkToggleButton *selection_toggle;
    GtkButton *send_button;
    GtkButton *clear_button;
    GtkButton *insert_button;
    GtkButton *replace_button;
    GtkWidget *status_label;
    GtkWidget *tools_chat_item;
    GtkWidget *tools_explain_item;

    CopilotConfig config;
    GPtrArray *messages;
    gchar *last_code_block;

    GCancellable *cancellable;
    gboolean request_inflight;
    SoupSession *session;
} CopilotState;

static void copilot_message_free(CopilotMessage *message)
{
    if (!message)
        return;
    g_free(message->role);
    g_free(message->content);
    g_free(message);
}

static void copilot_response_free(CopilotResponse *response)
{
    if (!response)
        return;
    g_free(response->reason);
    if (response->body)
        g_bytes_unref(response->body);
    g_free(response);
}

static void copilot_request_free(CopilotRequest *request)
{
    if (!request)
        return;
    g_free(request->endpoint);
    if (request->body)
        g_bytes_unref(request->body);
    if (request->session)
        g_object_unref(request->session);
    g_free(request);
}

static void copilot_config_init_defaults(CopilotConfig *config)
{
    config->endpoint = g_strdup(copilot_default_endpoint());
    config->api_key = g_strdup("");
    config->model = g_strdup(COPILOT_DEFAULT_MODEL);
    config->temperature = 0.2;
    config->system_prompt = g_strdup(COPILOT_DEFAULT_SYSTEM_PROMPT);
}

static void copilot_config_clear(CopilotConfig *config)
{
    g_clear_pointer(&config->endpoint, g_free);
    g_clear_pointer(&config->api_key, g_free);
    g_clear_pointer(&config->model, g_free);
    g_clear_pointer(&config->system_prompt, g_free);
}

static gchar *copilot_build_config_path(CopilotState *state)
{
    gchar *dir = g_build_filename(state->geany_data->app->configdir, "plugins", COPILOT_CONFIG_DIR, NULL);
    g_mkdir_with_parents(dir, 0700);
    gchar *path = g_build_filename(dir, COPILOT_CONFIG_FILE, NULL);
    g_free(dir);
    return path;
}

static void copilot_load_config(CopilotState *state)
{
    GKeyFile *key_file = g_key_file_new();
    g_autofree gchar *path = copilot_build_config_path(state);

    if (!g_key_file_load_from_file(key_file, path, G_KEY_FILE_NONE, NULL))
    {
        g_key_file_free(key_file);
        return;
    }

    gchar *endpoint = g_key_file_get_string(key_file, "copilot", "endpoint", NULL);
    gchar *api_key = g_key_file_get_string(key_file, "copilot", "api_key", NULL);
    gchar *model = g_key_file_get_string(key_file, "copilot", "model", NULL);
    gchar *system_prompt = g_key_file_get_string(key_file, "copilot", "system_prompt", NULL);
    GError *temp_error = NULL;
    gdouble temperature = g_key_file_get_double(key_file, "copilot", "temperature", &temp_error);

    if (endpoint)
    {
        g_free(state->config.endpoint);
        state->config.endpoint = endpoint;
    }
    if (api_key)
    {
        g_free(state->config.api_key);
        state->config.api_key = api_key;
    }
    if (model)
    {
        g_free(state->config.model);
        state->config.model = model;
    }
    if (system_prompt)
    {
        g_free(state->config.system_prompt);
        state->config.system_prompt = system_prompt;
    }
    if (!temp_error && temperature >= 0.0)
        state->config.temperature = temperature;
    g_clear_error(&temp_error);

    if (!state->config.endpoint || !*state->config.endpoint)
    {
        g_clear_pointer(&state->config.endpoint, g_free);
        state->config.endpoint = g_strdup(copilot_default_endpoint());
    }

    g_key_file_free(key_file);
}

static void copilot_save_config(CopilotState *state)
{
    GKeyFile *key_file = g_key_file_new();
    g_key_file_set_string(key_file, "copilot", "endpoint", state->config.endpoint ? state->config.endpoint : "");
    g_key_file_set_string(key_file, "copilot", "api_key", state->config.api_key ? state->config.api_key : "");
    g_key_file_set_string(key_file, "copilot", "model", state->config.model ? state->config.model : "");
    g_key_file_set_string(key_file, "copilot", "system_prompt", state->config.system_prompt ? state->config.system_prompt : "");
    g_key_file_set_double(key_file, "copilot", "temperature", state->config.temperature);

    g_autofree gchar *path = copilot_build_config_path(state);
    gsize length = 0;
    g_autofree gchar *data = g_key_file_to_data(key_file, &length, NULL);
    if (data)
        g_file_set_contents(path, data, (gssize) length, NULL);
    g_key_file_free(key_file);
}

static void copilot_set_status(CopilotState *state, const gchar *format, ...)
{
    if (!state->status_label)
        return;

    va_list args;
    va_start(args, format);
    gchar *text = g_strdup_vprintf(format, args);
    va_end(args);

    gtk_label_set_text(GTK_LABEL(state->status_label), text ? text : "");
    if (text && *text)
        ui_set_statusbar(FALSE, "%s", text);
    g_free(text);
}

static void copilot_scroll_chat(CopilotState *state)
{
    GtkTextIter iter;
    gtk_text_buffer_get_end_iter(state->chat_buffer, &iter);
    gtk_text_view_scroll_to_iter(state->chat_view, &iter, 0.0, FALSE, 0.0, 0.0);
}

static void copilot_append_chat(CopilotState *state, const gchar *speaker, const gchar *content)
{
    GtkTextIter end_iter;
    gtk_text_buffer_get_end_iter(state->chat_buffer, &end_iter);
    gchar *header = g_strdup_printf("%s:\n", speaker);
    gtk_text_buffer_insert(state->chat_buffer, &end_iter, header, -1);
    gtk_text_buffer_insert(state->chat_buffer, &end_iter, content ? content : "", -1);
    gtk_text_buffer_insert(state->chat_buffer, &end_iter, "\n\n", -1);
    g_free(header);
    copilot_scroll_chat(state);
}

static void copilot_messages_reset(CopilotState *state)
{
    g_ptr_array_set_size(state->messages, 0);
    if (state->config.system_prompt && *state->config.system_prompt)
    {
        CopilotMessage *message = g_new0(CopilotMessage, 1);
        message->role = g_strdup("system");
        message->content = g_strdup(state->config.system_prompt);
        g_ptr_array_add(state->messages, message);
    }
}

static void copilot_update_code_actions(CopilotState *state, const gchar *content)
{
    g_clear_pointer(&state->last_code_block, g_free);

    if (content)
    {
        GString *collected = g_string_new(NULL);
        const gchar *cursor = content;
        while (cursor && *cursor)
        {
            const gchar *fence_open = strstr(cursor, "```");
            if (!fence_open)
                break;

            const gchar *block_start = strchr(fence_open + 3, '\n');
            if (!block_start)
                break;

            const gchar *fence_close = strstr(block_start + 1, "```");
            if (!fence_close)
                break;

            gsize block_len = (gsize) (fence_close - (block_start + 1));
            if (block_len > 0)
            {
                if (collected->len > 0)
                    g_string_append(collected, "\n\n");
                g_string_append_len(collected, block_start + 1, block_len);
            }

            cursor = fence_close + 3;
        }

        if (collected->len > 0)
            state->last_code_block = g_string_free(collected, FALSE);
        else
            g_string_free(collected, TRUE);
    }

    gboolean has_code = state->last_code_block != NULL && *state->last_code_block;
    gtk_widget_set_sensitive(GTK_WIDGET(state->insert_button), has_code);
    gtk_widget_set_sensitive(GTK_WIDGET(state->replace_button), has_code);
}

static gchar *copilot_text_view_get_text(GtkTextView *view)
{
    GtkTextBuffer *buffer = gtk_text_view_get_buffer(view);
    GtkTextIter start;
    GtkTextIter end;
    gtk_text_buffer_get_start_iter(buffer, &start);
    gtk_text_buffer_get_end_iter(buffer, &end);
    return gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
}

static gchar *copilot_entry_get_text(GtkEntry *entry)
{
    if (!GTK_IS_ENTRY(entry))
        return NULL;
    const gchar *text = gtk_entry_get_text(entry);
    return g_strdup(text ? text : "");
}

static void copilot_entry_clear(GtkEntry *entry)
{
    if (GTK_IS_ENTRY(entry))
        gtk_entry_set_text(entry, "");
}

static gchar *copilot_get_selection_text(void)
{
    GeanyDocument *doc = document_get_current();
    if (!DOC_VALID(doc) || !doc->editor)
        return NULL;

    ScintillaObject *sci = doc->editor->sci;
    if (!sci)
        return NULL;

    if (!sci_has_selection(sci))
        return NULL;

    return sci_get_selection_contents(sci);
}

static gchar *copilot_prepare_prompt(CopilotState *state, const gchar *raw_prompt)
{
    g_autofree gchar *selection = NULL;
    if (state->selection_toggle && gtk_toggle_button_get_active(state->selection_toggle))
        selection = copilot_get_selection_text();

    if (!selection || !*selection)
        return g_strdup(raw_prompt);

    GeanyDocument *doc = document_get_current();
    const gchar *filename = doc ? DOC_FILENAME(doc) : "untitled";
    GString *builder = g_string_new(raw_prompt);
    g_string_append(builder, "\n\n<selection origin=\"");
    g_string_append(builder, filename);
    g_string_append(builder, "\">\n```\n");
    g_string_append(builder, selection);
    g_string_append(builder, "\n```\n</selection>");
    return g_string_free(builder, FALSE);
}

static void copilot_add_message(CopilotState *state, const gchar *role, const gchar *content)
{
    CopilotMessage *message = g_new0(CopilotMessage, 1);
    message->role = g_strdup(role);
    message->content = g_strdup(content);
    g_ptr_array_add(state->messages, message);
}

static gchar *copilot_build_gemini_payload(CopilotState *state)
{
    JsonBuilder *builder = json_builder_new();
    json_builder_begin_object(builder);

    GString *system_text = g_string_new(NULL);

    json_builder_set_member_name(builder, "contents");
    json_builder_begin_array(builder);
    for (guint i = 0; i < state->messages->len; i++)
    {
        CopilotMessage *message = g_ptr_array_index(state->messages, i);
        if (!message || !message->role)
            continue;

        if (g_ascii_strcasecmp(message->role, "system") == 0)
        {
            if (message->content)
            {
                if (system_text->len > 0)
                    g_string_append_c(system_text, '\n');
                g_string_append(system_text, message->content);
            }
            continue;
        }

        const gchar *role = g_ascii_strcasecmp(message->role, "assistant") == 0 ? "model" : "user";

        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "role");
        json_builder_add_string_value(builder, role);
        json_builder_set_member_name(builder, "parts");
        json_builder_begin_array(builder);
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "text");
        json_builder_add_string_value(builder, message->content ? message->content : "");
        json_builder_end_object(builder);
        json_builder_end_array(builder);
        json_builder_end_object(builder);
    }
    json_builder_end_array(builder);

    if (system_text->len > 0)
    {
        json_builder_set_member_name(builder, "systemInstruction");
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "parts");
        json_builder_begin_array(builder);
        json_builder_begin_object(builder);
        json_builder_set_member_name(builder, "text");
        json_builder_add_string_value(builder, system_text->str);
        json_builder_end_object(builder);
        json_builder_end_array(builder);
        json_builder_end_object(builder);
    }

    json_builder_set_member_name(builder, "generationConfig");
    json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "temperature");
    json_builder_add_double_value(builder, state->config.temperature);
    json_builder_end_object(builder);

    json_builder_end_object(builder);

    JsonGenerator *generator = json_generator_new();
    JsonNode *root = json_builder_get_root(builder);
    json_generator_set_root(generator, root);
    gchar *payload = json_generator_to_data(generator, NULL);

    json_node_free(root);
    g_object_unref(generator);
    g_object_unref(builder);
    g_string_free(system_text, TRUE);

    return payload;
}

static gchar *copilot_build_payload(CopilotState *state)
{
    return copilot_build_gemini_payload(state);
}

static CopilotRequest *copilot_request_create(CopilotState *state, gchar *payload)
{
    if (!payload)
        return NULL;

    CopilotRequest *request = g_new0(CopilotRequest, 1);

    gsize payload_len = strlen(payload);
    request->body = g_bytes_new_take(payload, payload_len);
    if (state->session)
    {
        request->session = g_object_ref(state->session);
    }
    else
    {
        request->session = soup_session_new();
        if (request->session)
            g_object_set(request->session,
                         "timeout", 30,
                         "user-agent", COPILOT_HTTP_USER_AGENT,
                         NULL);
    }

    const gchar *base = (state->config.endpoint && *state->config.endpoint) ?
                           state->config.endpoint :
                           copilot_default_endpoint();
    g_autofree gchar *trimmed = copilot_trim_trailing_slash(base);
    request->endpoint = g_strdup_printf("%s/models/%s:generateContent?key=%s",
                                        trimmed,
                                        state->config.model ? state->config.model : "",
                                        state->config.api_key ? state->config.api_key : "");

    return request;
}

static void copilot_request_worker(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
    CopilotRequest *request = task_data;
    GError *error = NULL;

    SoupSession *session = request->session;
    if (!session)
    {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "HTTP session unavailable");
        return;
    }

    SoupMessage *message = soup_message_new("POST", request->endpoint);
    if (!message)
    {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Failed to create HTTP request");
        return;
    }

    SoupMessageHeaders *headers = soup_message_get_request_headers(message);
    soup_message_headers_append(headers, "Content-Type", "application/json");

    soup_message_set_request_body_from_bytes(message, "application/json", g_bytes_ref(request->body));

    GBytes *body = soup_session_send_and_read(session, message, cancellable, &error);
    if (error)
    {
        g_object_unref(message);
        g_task_return_error(task, error);
        return;
    }

    CopilotResponse *response = g_new0(CopilotResponse, 1);
    response->status = soup_message_get_status(message);
    response->reason = g_strdup(soup_message_get_reason_phrase(message));
    response->body = body;

    g_object_unref(message);

    g_task_return_pointer(task, response, (GDestroyNotify) copilot_response_free);
}

static gchar *copilot_bytes_to_string(GBytes *bytes)
{
    if (!bytes)
        return NULL;
    gsize length = 0;
    const gchar *data = g_bytes_get_data(bytes, &length);
    return g_strndup(data, (gssize) length);
}

static void copilot_request_complete(GObject *source, GAsyncResult *result, gpointer user_data)
{
    CopilotState *state = user_data;
    state->request_inflight = FALSE;
    gtk_widget_set_sensitive(GTK_WIDGET(state->send_button), TRUE);
    if (state->prompt_entry)
        gtk_widget_set_sensitive(GTK_WIDGET(state->prompt_entry), TRUE);
    if (state->selection_toggle)
        gtk_widget_set_sensitive(GTK_WIDGET(state->selection_toggle), TRUE);
    g_clear_object(&state->cancellable);

    GError *error = NULL;
    CopilotResponse *response = g_task_propagate_pointer(G_TASK(result), &error);

    if (error)
    {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        {
            copilot_set_status(state, "Request cancelled");
        }
        else
        {
            copilot_set_status(state, "Request failed: %s", error->message);
            copilot_append_chat(state, "Error", error->message);
        }
        g_clear_error(&error);
        return;
    }

    g_autofree gchar *body_text = copilot_bytes_to_string(response->body);
    if (response->status < 200 || response->status >= 300)
    {
        const gchar *fallback_body = (body_text && *body_text) ? body_text : "No response body";
        gboolean handled = FALSE;

        if (body_text && *body_text)
        {
            JsonParser *error_parser = json_parser_new();
            if (json_parser_load_from_data(error_parser, body_text, -1, NULL))
            {
                JsonNode *error_root = json_parser_get_root(error_parser);
                if (JSON_NODE_HOLDS_OBJECT(error_root))
                {
                    JsonObject *root_obj = json_node_get_object(error_root);
                    if (json_object_has_member(root_obj, "error"))
                    {
                        JsonObject *error_obj = json_object_get_object_member(root_obj, "error");
                        if (error_obj)
                        {
                            const gchar *message = NULL;
                            const gchar *status_token = NULL;
                            gint code_value = 0;
                            gboolean have_code = FALSE;

                            if (json_object_has_member(error_obj, "message"))
                                message = json_object_get_string_member(error_obj, "message");
                            if (json_object_has_member(error_obj, "status"))
                                status_token = json_object_get_string_member(error_obj, "status");
                            if (json_object_has_member(error_obj, "code"))
                            {
                                JsonNode *code_node = json_object_get_member(error_obj, "code");
                                if (code_node && JSON_NODE_HOLDS_VALUE(code_node))
                                {
                                    code_value = (gint) json_node_get_int(code_node);
                                    have_code = TRUE;
                                }
                            }

                            if (message || status_token || have_code)
                            {
                                handled = TRUE;
                                g_autofree gchar *status_line = NULL;
                                if (status_token && have_code)
                                    status_line = g_strdup_printf("Gemini error %s (%d)", status_token, code_value);
                                else if (status_token)
                                    status_line = g_strdup_printf("Gemini error %s", status_token);
                                else if (have_code)
                                    status_line = g_strdup_printf("Gemini error (%d)", code_value);
                                else
                                    status_line = g_strdup("Gemini error");

                                if (message && *message)
                                {
                                    copilot_set_status(state, "%s: %s", status_line, message);
                                    copilot_append_chat(state, "Error", message);
                                }
                                else
                                {
                                    copilot_set_status(state, "%s", status_line);
                                    copilot_append_chat(state, "Error", fallback_body);
                                }
                            }
                        }
                    }
                }
            }
            g_object_unref(error_parser);
        }

        if (!handled)
        {
            copilot_set_status(state, "HTTP %u %s", response->status, response->reason ? response->reason : "");
            copilot_append_chat(state, "Error", fallback_body);
        }

        copilot_response_free(response);
        return;
    }

    JsonParser *parser = json_parser_new();
    if (!json_parser_load_from_data(parser, body_text ? body_text : "", -1, &error))
    {
        copilot_set_status(state, "Failed to parse response");
        copilot_append_chat(state, "Error", error->message);
        g_error_free(error);
        g_object_unref(parser);
        copilot_response_free(response);
        return;
    }

    JsonNode *root = json_parser_get_root(parser);
    const gchar *assistant_text = NULL;
    g_autofree gchar *gemini_text = NULL;

    JsonObject *root_obj = json_node_get_object(root);
    JsonArray *candidates = json_object_get_array_member(root_obj, "candidates");
    if (candidates && json_array_get_length(candidates) > 0)
    {
        JsonObject *candidate = json_array_get_object_element(candidates, 0);
        JsonObject *content = json_object_get_object_member(candidate, "content");
        if (content)
        {
            JsonArray *parts = json_object_get_array_member(content, "parts");
            if (parts && json_array_get_length(parts) > 0)
            {
                GString *builder = g_string_new(NULL);
                for (guint i = 0; i < json_array_get_length(parts); i++)
                {
                    JsonObject *part = json_array_get_object_element(parts, i);
                    if (!part || !json_object_has_member(part, "text"))
                        continue;
                    const gchar *segment = json_object_get_string_member(part, "text");
                    if (segment && *segment)
                    {
                        if (builder->len > 0)
                            g_string_append_c(builder, '\n');
                        g_string_append(builder, segment);
                    }
                }
                if (builder->len > 0)
                    gemini_text = g_string_free(builder, FALSE);
                else
                    g_string_free(builder, TRUE);
            }
        }
    }
    assistant_text = gemini_text;

    if (!assistant_text)
    {
        copilot_set_status(state, "Assistant response missing");
        copilot_append_chat(state, "Assistant", "(empty response)");
    }
    else
    {
        copilot_append_chat(state, "Assistant", assistant_text);
        copilot_add_message(state, "assistant", assistant_text);
        copilot_update_code_actions(state, assistant_text);
        copilot_set_status(state, "Assistant responded successfully");
    }

    g_object_unref(parser);
    copilot_response_free(response);
}

static gboolean copilot_validate_config(CopilotState *state)
{
    if (!state->config.model || !*state->config.model)
    {
        copilot_set_status(state, "Configure a model before sending requests");
        return FALSE;
    }
    if (!state->config.api_key || !*state->config.api_key)
    {
        copilot_set_status(state, "Provide a Gemini API key before sending requests");
        return FALSE;
    }
    return TRUE;
}

static void copilot_start_request(CopilotState *state)
{
    if (!copilot_validate_config(state))
        return;

    gchar *payload = copilot_build_payload(state);
    if (!payload)
    {
        copilot_set_status(state, "Unable to build request body");
        return;
    }

    CopilotRequest *request = copilot_request_create(state, payload);
    if (!request || !request->endpoint || !*request->endpoint)
    {
        if (request)
            copilot_request_free(request);
        copilot_set_status(state, "Incomplete Gemini configuration");
        return;
    }

    g_clear_object(&state->cancellable);
    state->cancellable = g_cancellable_new();

    GTask *task = g_task_new(NULL, state->cancellable, copilot_request_complete, state);
    g_task_set_task_data(task, request, (GDestroyNotify) copilot_request_free);
    g_task_run_in_thread(task, copilot_request_worker);
    g_object_unref(task);

    state->request_inflight = TRUE;
    gtk_widget_set_sensitive(GTK_WIDGET(state->send_button), FALSE);
    if (state->prompt_entry)
        gtk_widget_set_sensitive(GTK_WIDGET(state->prompt_entry), FALSE);
    if (state->selection_toggle)
        gtk_widget_set_sensitive(GTK_WIDGET(state->selection_toggle), FALSE);
    copilot_set_status(state, "Waiting for assistant response...");
}

static void copilot_submit_prompt(CopilotState *state, const gchar *prompt)
{
    if (state->request_inflight)
    {
        copilot_set_status(state, "Request in progress... please wait");
        return;
    }

    g_autofree gchar *prepared = copilot_prepare_prompt(state, prompt);
    copilot_append_chat(state, "You", prepared);
    copilot_add_message(state, "user", prepared);
    copilot_start_request(state);
}

static void copilot_on_send(GtkButton *button, gpointer user_data)
{
    (void) button;
    CopilotState *state = user_data;
    gchar *prompt = copilot_entry_get_text(state->prompt_entry);
    if (!prompt || !*prompt)
    {
        g_free(prompt);
        copilot_set_status(state, "Enter a prompt to start a chat");
        return;
    }

    copilot_submit_prompt(state, prompt);
    copilot_entry_clear(state->prompt_entry);
    g_free(prompt);
}

static void copilot_on_prompt_activate(GtkEntry *entry, gpointer user_data)
{
    (void) entry;
    copilot_on_send(NULL, user_data);
}

static void copilot_on_clear(GtkButton *button, gpointer user_data)
{
    (void) button;
    CopilotState *state = user_data;
    copilot_messages_reset(state);
    gtk_text_buffer_set_text(state->chat_buffer, "", -1);
    copilot_update_code_actions(state, NULL);
    copilot_entry_clear(state->prompt_entry);
    copilot_set_status(state, "Conversation reset");
}

static void copilot_apply_code(CopilotState *state, gboolean replace_selection)
{
    if (!state->last_code_block)
    {
        copilot_set_status(state, "No code snippet available");
        return;
    }

    GeanyDocument *doc = document_get_current();
    if (!DOC_VALID(doc) || !doc->editor)
    {
        copilot_set_status(state, "Open a document to insert code");
        return;
    }

    ScintillaObject *sci = doc->editor->sci;
    if (!sci)
        return;

    sci_start_undo_action(sci);
    if (replace_selection && sci_has_selection(sci))
    {
        sci_replace_sel(sci, state->last_code_block);
    }
    else
    {
        gint pos = sci_get_current_position(sci);
        sci_insert_text(sci, pos, state->last_code_block);
        sci_set_current_position(sci, pos + (gint) strlen(state->last_code_block), TRUE);
    }
    sci_end_undo_action(sci);
    copilot_set_status(state, "Inserted assistant snippet");
}

static void copilot_on_insert(GtkButton *button, gpointer user_data)
{
    (void) button;
    copilot_apply_code(user_data, FALSE);
}

static void copilot_on_replace(GtkButton *button, gpointer user_data)
{
    (void) button;
    copilot_apply_code(user_data, TRUE);
}

static void copilot_focus_panel(CopilotState *state)
{
    GtkWidget *notebook = state->geany_data->main_widgets->sidebar_notebook;
    if (!GTK_IS_NOTEBOOK(notebook))
        return;

    gint page = gtk_notebook_page_num(GTK_NOTEBOOK(notebook), state->panel);
    if (page != -1)
    {
        gtk_notebook_set_current_page(GTK_NOTEBOOK(notebook), page);
        gtk_widget_show(state->panel);
        if (state->prompt_entry)
            gtk_widget_grab_focus(GTK_WIDGET(state->prompt_entry));
    }
}

static void copilot_menu_focus(GtkMenuItem *menuitem, gpointer user_data)
{
    (void) menuitem;
    copilot_focus_panel(user_data);
}

static void copilot_menu_explain(GtkMenuItem *menuitem, gpointer user_data)
{
    (void) menuitem;
    CopilotState *state = user_data;
    g_autofree gchar *selection = copilot_get_selection_text();
    if (!selection || !*selection)
    {
        copilot_set_status(state, "Select code to explain");
        return;
    }

    GString *prompt = g_string_new("Explain the following code:");
    g_string_append(prompt, "\n\n```\n");
    g_string_append(prompt, selection);
    g_string_append(prompt, "\n```");

    copilot_append_chat(state, "You", prompt->str);
    copilot_add_message(state, "user", prompt->str);
    copilot_start_request(state);
    g_string_free(prompt, TRUE);
}

static GtkWidget *copilot_build_panel(CopilotState *state)
{
    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(outer, 200, -1);

    GtkWidget *chat_scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(chat_scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(chat_scroller), 200);
    gtk_widget_set_hexpand(chat_scroller, TRUE);
    gtk_widget_set_vexpand(chat_scroller, TRUE);
    state->chat_view = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_text_view_set_editable(state->chat_view, FALSE);
    gtk_text_view_set_wrap_mode(state->chat_view, GTK_WRAP_WORD_CHAR);
    gtk_container_add(GTK_CONTAINER(chat_scroller), GTK_WIDGET(state->chat_view));
    gtk_box_pack_start(GTK_BOX(outer), chat_scroller, TRUE, TRUE, 0);
    state->chat_buffer = gtk_text_view_get_buffer(state->chat_view);

    GtkWidget *input_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(outer), input_row, FALSE, FALSE, 0);

    state->prompt_entry = GTK_ENTRY(gtk_entry_new());
    gtk_entry_set_placeholder_text(state->prompt_entry, "Ask Gemini…");
    gtk_widget_set_hexpand(GTK_WIDGET(state->prompt_entry), TRUE);
    gtk_box_pack_start(GTK_BOX(input_row), GTK_WIDGET(state->prompt_entry), TRUE, TRUE, 0);
    g_signal_connect(state->prompt_entry, "activate", G_CALLBACK(copilot_on_prompt_activate), state);

    state->send_button = GTK_BUTTON(gtk_button_new_with_label("Send"));
    g_signal_connect(state->send_button, "clicked", G_CALLBACK(copilot_on_send), state);
    gtk_box_pack_end(GTK_BOX(input_row), GTK_WIDGET(state->send_button), FALSE, FALSE, 0);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_pack_start(GTK_BOX(outer), actions, FALSE, FALSE, 0);

    state->selection_toggle = GTK_TOGGLE_BUTTON(gtk_check_button_new_with_label("Include selection"));
    gtk_widget_set_halign(GTK_WIDGET(state->selection_toggle), GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(actions), GTK_WIDGET(state->selection_toggle), FALSE, FALSE, 0);

    state->clear_button = GTK_BUTTON(gtk_button_new_with_label("Clear"));
    g_signal_connect(state->clear_button, "clicked", G_CALLBACK(copilot_on_clear), state);
    gtk_widget_set_halign(GTK_WIDGET(state->clear_button), GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(actions), GTK_WIDGET(state->clear_button), FALSE, FALSE, 0);

    state->replace_button = GTK_BUTTON(gtk_button_new_with_label("Replace selection"));
    g_signal_connect(state->replace_button, "clicked", G_CALLBACK(copilot_on_replace), state);
    gtk_widget_set_sensitive(GTK_WIDGET(state->replace_button), FALSE);
    gtk_widget_set_halign(GTK_WIDGET(state->replace_button), GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(actions), GTK_WIDGET(state->replace_button), FALSE, FALSE, 0);

    state->insert_button = GTK_BUTTON(gtk_button_new_with_label("Insert at cursor"));
    g_signal_connect(state->insert_button, "clicked", G_CALLBACK(copilot_on_insert), state);
    gtk_widget_set_sensitive(GTK_WIDGET(state->insert_button), FALSE);
    gtk_widget_set_halign(GTK_WIDGET(state->insert_button), GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(actions), GTK_WIDGET(state->insert_button), FALSE, FALSE, 0);

    state->status_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(state->status_label), 0.0);
    gtk_box_pack_start(GTK_BOX(outer), state->status_label, FALSE, FALSE, 0);

    return outer;
}

static void copilot_register_menu_items(CopilotState *state)
{
    GtkWidget *tools_menu = state->geany_data->main_widgets->tools_menu;
    if (!GTK_IS_MENU_SHELL(tools_menu))
        return;

    state->tools_chat_item = gtk_menu_item_new_with_mnemonic("Copilot _Chat");
    g_signal_connect(state->tools_chat_item, "activate", G_CALLBACK(copilot_menu_focus), state);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), state->tools_chat_item);
    gtk_widget_show(state->tools_chat_item);

    state->tools_explain_item = gtk_menu_item_new_with_label("Copilot Explain Selection");
    g_signal_connect(state->tools_explain_item, "activate", G_CALLBACK(copilot_menu_explain), state);
    gtk_menu_shell_append(GTK_MENU_SHELL(tools_menu), state->tools_explain_item);
    gtk_widget_show(state->tools_explain_item);

    ui_add_document_sensitive(state->tools_explain_item);
}

static void copilot_unregister_menu_items(CopilotState *state)
{
    if (state->tools_chat_item)
    {
        gtk_widget_destroy(state->tools_chat_item);
        state->tools_chat_item = NULL;
    }
    if (state->tools_explain_item)
    {
        gtk_widget_destroy(state->tools_explain_item);
        state->tools_explain_item = NULL;
    }
}

static gboolean copilot_init(GeanyPlugin *plugin, gpointer pdata)
{
    CopilotState *state = g_new0(CopilotState, 1);
    state->plugin = plugin;
    state->geany_data = plugin->geany_data;
    state->session = soup_session_new();
    if (state->session)
        g_object_set(state->session,
                     "timeout", 30,
                     "user-agent", COPILOT_HTTP_USER_AGENT,
                     NULL);
    state->messages = g_ptr_array_new_with_free_func((GDestroyNotify) copilot_message_free);
    copilot_config_init_defaults(&state->config);
    copilot_load_config(state);
    copilot_messages_reset(state);

    state->panel = copilot_build_panel(state);

    GtkWidget *notebook = state->geany_data->main_widgets->sidebar_notebook;
    if (GTK_IS_NOTEBOOK(notebook))
    {
        GtkWidget *tab_label = gtk_label_new(COPILOT_PLUGIN_DISPLAY_NAME);
        gtk_notebook_append_page(GTK_NOTEBOOK(notebook), state->panel, tab_label);
        gtk_widget_show(tab_label);
        gtk_widget_show_all(state->panel);
    }

    copilot_register_menu_items(state);
    copilot_set_status(state, "Ready");

    geany_plugin_set_data(plugin, state, (GDestroyNotify) NULL);
    return TRUE;
}

static void copilot_cancel_request(CopilotState *state)
{
    if (state->cancellable)
        g_cancellable_cancel(state->cancellable);
}

static void copilot_cleanup(GeanyPlugin *plugin, gpointer pdata)
{
    CopilotState *state = pdata;
    if (!state)
        return;

    if (state->request_inflight)
    {
        copilot_cancel_request(state);
        for (guint i = 0; i < 10 && state->request_inflight; i++)
            g_main_context_iteration(NULL, FALSE);
    }

    copilot_unregister_menu_items(state);

    GtkWidget *notebook = state->geany_data->main_widgets->sidebar_notebook;
    if (GTK_IS_NOTEBOOK(notebook) && state->panel)
    {
        gint page = gtk_notebook_page_num(GTK_NOTEBOOK(notebook), state->panel);
        if (page != -1)
            gtk_notebook_remove_page(GTK_NOTEBOOK(notebook), page);
    }
    if (state->panel)
    {
        gtk_widget_destroy(state->panel);
        state->panel = NULL;
    }

    if (state->cancellable)
        g_object_unref(state->cancellable);

    copilot_config_clear(&state->config);
    if (state->messages)
        g_ptr_array_free(state->messages, TRUE);
    g_free(state->last_code_block);
    if (state->session)
        g_object_unref(state->session);
    g_free(state);
}

static void copilot_on_config_response(GtkDialog *dialog, gint response, gpointer user_data)
{
    CopilotState *state = user_data;
    if (response != GTK_RESPONSE_OK && response != GTK_RESPONSE_APPLY)
        return;

    GtkEntry *endpoint_entry = GTK_ENTRY(g_object_get_data(G_OBJECT(dialog), "copilot-endpoint"));
    GtkEntry *api_entry = GTK_ENTRY(g_object_get_data(G_OBJECT(dialog), "copilot-api"));
    GtkEntry *model_entry = GTK_ENTRY(g_object_get_data(G_OBJECT(dialog), "copilot-model"));
    GtkSpinButton *temperature_spin = GTK_SPIN_BUTTON(g_object_get_data(G_OBJECT(dialog), "copilot-temperature"));
    GtkTextView *system_view = GTK_TEXT_VIEW(g_object_get_data(G_OBJECT(dialog), "copilot-system"));
    gchar *system_prompt = copilot_text_view_get_text(system_view);

    g_free(state->config.endpoint);
    state->config.endpoint = g_strdup(gtk_entry_get_text(endpoint_entry));
    g_free(state->config.api_key);
    state->config.api_key = g_strdup(gtk_entry_get_text(api_entry));
    g_free(state->config.model);
    state->config.model = g_strdup(gtk_entry_get_text(model_entry));
    state->config.temperature = gtk_spin_button_get_value(temperature_spin);

    if (!state->config.endpoint || !*state->config.endpoint)
    {
        g_clear_pointer(&state->config.endpoint, g_free);
        state->config.endpoint = g_strdup(copilot_default_endpoint());
    }

    g_free(state->config.system_prompt);
    state->config.system_prompt = g_strdup(system_prompt);
    g_free(system_prompt);

    copilot_save_config(state);
    copilot_messages_reset(state);
    copilot_set_status(state, "Configuration saved");
}

static GtkWidget *copilot_configure(GeanyPlugin *plugin, GtkDialog *dialog, gpointer pdata)
{
    CopilotState *state = pdata;
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 6);

    gint row = 0;

    GtkWidget *endpoint_label = gtk_label_new("Endpoint URL");
    gtk_label_set_xalign(GTK_LABEL(endpoint_label), 0.0);
    gtk_grid_attach(GTK_GRID(grid), endpoint_label, 0, row, 1, 1);
    GtkWidget *endpoint_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(endpoint_entry), state->config.endpoint ? state->config.endpoint : "");
    gtk_grid_attach(GTK_GRID(grid), endpoint_entry, 1, row, 1, 1);
    row++;

    GtkWidget *api_label = gtk_label_new("API Key");
    gtk_label_set_xalign(GTK_LABEL(api_label), 0.0);
    gtk_grid_attach(GTK_GRID(grid), api_label, 0, row, 1, 1);
    GtkWidget *api_entry = gtk_entry_new();
    gtk_entry_set_visibility(GTK_ENTRY(api_entry), FALSE);
    gtk_entry_set_text(GTK_ENTRY(api_entry), state->config.api_key ? state->config.api_key : "");
    gtk_grid_attach(GTK_GRID(grid), api_entry, 1, row, 1, 1);
    row++;

    GtkWidget *model_label = gtk_label_new("Model");
    gtk_label_set_xalign(GTK_LABEL(model_label), 0.0);
    gtk_grid_attach(GTK_GRID(grid), model_label, 0, row, 1, 1);
    GtkWidget *model_entry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(model_entry), state->config.model ? state->config.model : "");
    gtk_grid_attach(GTK_GRID(grid), model_entry, 1, row, 1, 1);
    row++;

    GtkWidget *temperature_label = gtk_label_new("Temperature");
    gtk_label_set_xalign(GTK_LABEL(temperature_label), 0.0);
    gtk_grid_attach(GTK_GRID(grid), temperature_label, 0, row, 1, 1);
    GtkWidget *temperature_spin = gtk_spin_button_new_with_range(0.0, 2.0, 0.05);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(temperature_spin), state->config.temperature);
    gtk_grid_attach(GTK_GRID(grid), temperature_spin, 1, row, 1, 1);
    row++;

    GtkWidget *system_label = gtk_label_new("System Prompt");
    gtk_label_set_xalign(GTK_LABEL(system_label), 0.0);
    gtk_grid_attach(GTK_GRID(grid), system_label, 0, row, 1, 1);
    GtkWidget *system_scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(system_scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(system_scroller, 320, 160);
    GtkWidget *system_view = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(system_view), GTK_WRAP_WORD_CHAR);
    gtk_container_add(GTK_CONTAINER(system_scroller), system_view);
    GtkTextBuffer *system_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(system_view));
    gtk_text_buffer_set_text(system_buffer, state->config.system_prompt ? state->config.system_prompt : "", -1);
    gtk_grid_attach(GTK_GRID(grid), system_scroller, 1, row, 1, 1);

    gtk_widget_show_all(grid);

    g_object_set_data(G_OBJECT(dialog), "copilot-endpoint", endpoint_entry);
    g_object_set_data(G_OBJECT(dialog), "copilot-api", api_entry);
    g_object_set_data(G_OBJECT(dialog), "copilot-model", model_entry);
    g_object_set_data(G_OBJECT(dialog), "copilot-temperature", temperature_spin);
    g_object_set_data(G_OBJECT(dialog), "copilot-system", system_view);

    g_signal_connect(dialog, "response", G_CALLBACK(copilot_on_config_response), state);

    return grid;
}

void geany_load_module(GeanyPlugin *plugin)
{
    plugin->info->name = COPILOT_PLUGIN_DISPLAY_NAME;
    plugin->info->description = "AI-assisted coding inside Geany";
    plugin->info->version = "0.1.0";
    plugin->info->author = "Geany Copilot Project";

    plugin->funcs->init = copilot_init;
    plugin->funcs->cleanup = copilot_cleanup;
    plugin->funcs->configure = copilot_configure;

    GEANY_PLUGIN_REGISTER(plugin, COPILOT_PLUGIN_MIN_API);
}
