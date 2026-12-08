local json = require('vendor.rxi.json')

local M = {}

function M.decode(raw)
    if type(raw) ~= 'string' then
        return nil, 'Invalid tool arguments: expected a JSON-encoded object string'
    end
    local ok, value = pcall(json.decode, raw, true)
    if not ok then
        local location = tostring(value):match(' at line %d+ col %d+$') or ''
        return nil, 'Invalid JSON arguments' .. location
    end
    if type(value) ~= 'table' or not raw:match('^[ \t\r\n]*{') then
        return nil, 'Invalid tool arguments: expected object'
    end
    return value
end

-- Preserve call IDs and their paired results. The placeholder is history only
-- and must never be passed back to the dispatcher for execution.
function M.replay(raw)
    return M.decode(raw) and raw or '{}'
end

function M.sanitize_history(messages)
    local sanitized = messages
    for i, message in ipairs(messages or {}) do
        if message.role == 'assistant' and type(message.tool_calls) == 'table' then
            local calls
            for j, call in ipairs(message.tool_calls) do
                local fn = call['function']
                if type(fn) == 'table' then
                    local arguments = M.replay(fn.arguments)
                    if arguments ~= fn.arguments then
                        if not calls then
                            calls = {}
                            for k, item in ipairs(message.tool_calls) do calls[k] = item end
                        end
                        local copy, function_copy = {}, {}
                        for k, v in pairs(call) do copy[k] = v end
                        for k, v in pairs(fn) do function_copy[k] = v end
                        function_copy.arguments = arguments
                        copy['function'] = function_copy
                        calls[j] = copy
                    end
                end
            end
            if calls then
                local copy = {}
                for k, v in pairs(message) do copy[k] = v end
                copy.tool_calls = calls
                if sanitized == messages then
                    sanitized = {}
                    for k, item in ipairs(messages) do sanitized[k] = item end
                end
                sanitized[i] = copy
            end
        end
    end
    return sanitized
end

-- An interrupted turn may have published the call before its result. Complete
-- that protocol exchange on replay without assuming anything about side effects.
function M.replay_history(messages)
    messages = M.sanitize_history(messages)
    local repaired, start = nil, 1
    for i, message in ipairs(messages or {}) do
        if message.role == 'assistant' and not message.responses and type(message.tool_calls) == 'table' then
            local received, boundary = {}, i + 1
            while messages[boundary] and messages[boundary].role == 'tool' do
                local id = messages[boundary].tool_call_id
                if id then received[id] = true end
                boundary = boundary + 1
            end
            for _, call in ipairs(message.tool_calls) do
                local id = call.id
                if type(id) == 'string' and id ~= '' and not received[id] then
                    repaired = repaired or {}
                    for j = start, boundary - 1 do repaired[#repaired + 1] = messages[j] end
                    start = boundary
                    repaired[#repaired + 1] = {
                        role='tool', tool_call_id=id,
                        content='No result was recorded for this tool call. It may have been interrupted. ' ..
                            'Verify the current state before repeating an operation that can change it.',
                    }
                    received[id] = true
                end
            end
        end
    end
    if not repaired then return messages end
    for j = start, #messages do repaired[#repaired + 1] = messages[j] end
    return repaired
end

return M
