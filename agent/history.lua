-- Model history is independent of the terminal transcript. Each assistant UI
-- record may carry the exact structured messages produced by its agent run.
local json = require('vendor.rxi.json')
local tool_arguments = require('agent.tool_arguments')
local M = {}
local function copy(message)
    if type(message) ~= 'table' or not ({user=true, assistant=true, tool=true, system=true, developer=true})[message.role] then
        error('Invalid persisted model history message')
    end
    local out = {}
    for _, key in ipairs({'role','content','tool_calls','tool_call_id','reasoning',
        'reasoning_content','reasoning_details','name','responses'}) do out[key] = message[key] end
    return out
end
function M.expand(messages)
    local result = {}
    local function append(message)
        if message.context_reset == true then
            if message.role ~= 'user' then error('Invalid compacted history marker') end
            result = {}
        end
        result[#result + 1] = copy(message)
    end
    for _, message in ipairs(messages or {}) do
        if message.model_history_json then
            local ok, decoded = pcall(json.decode, message.model_history_json)
            if not ok or type(decoded) ~= 'table' or #decoded == 0 then
                error('Cannot restore structured model history')
            end
            for _, item in ipairs(decoded) do
                if type(item) ~= 'table' or item.role == 'system' or item.role == 'developer' then
                    error('Invalid instruction role in persisted turn')
                end
                append(item)
            end
        else append(message) end
    end
    return tool_arguments.replay_history(result)
end
function M.encode(messages, initial, excluded, text, reset_message)
    local result = {}
    for _, message in ipairs(messages or {}) do
        if not initial[message] and not excluded[message] then
            local item = copy(message)
            if message == reset_message then item.context_reset = true end
            result[#result+1] = item
        end
    end
    local last = result[#result]
    if type(text) == 'string' and text ~= '' and not (last and last.responses and last.content == text) then
        result[#result+1] = {role='assistant', content=text}
    end
    return #result > 0 and json.encode(result) or nil
end
return M
