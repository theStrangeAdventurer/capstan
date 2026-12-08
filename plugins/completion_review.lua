-- Optional tool: runtime collects it only when completion review is enabled.
-- The runtime tool handler owns the completion handshake, never this fallback.
local plugin = {
    id = 'completion_review',
    name = 'Completion Review',
    description = 'Request acceptance of a result through runtime completion review',
}

plugin.tool = {
    name = 'request_completion',
    permission = false,
    description = 'Call this tool alone, after all other tools finish. Pass exactly two fields: status and nonblank text. Example: {"status":"ready","text":"Fixed the parser and ran its tests."} Use ready for the final answer to a completed task. Use review only when the user explicitly asks for a review, and describe its scope in text. Use question to ask for required input, or blocked to explain why work cannot continue. For ordinary conversation and progress updates, reply in text.',
    parameters = {
        type = 'object',
        properties = {
            status = {type = 'string', enum = {'ready', 'review', 'question', 'blocked'}},
            text = {type = 'string', minLength = 1, description = 'Nonblank final answer, review scope, question, or blocker explanation. Limit: 128 KiB.'},
        },
        required = {'status', 'text'},
        additionalProperties = false,
    },
}

function plugin.handler(_ctx)
    local err = 'request_completion is only available through the active runtime completion-review handler.'
    return err, err, false
end

return plugin
