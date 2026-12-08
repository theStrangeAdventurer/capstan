package.path = './?.lua;' .. package.path
local history=require('agent.history')
local json=require('vendor.rxi.json')
local initial={role='user',content='question'}
local transient={role='system',content='runtime state'}
local messages={initial,transient,
    {role='assistant',content='reading',reasoning_content='continuity',
     tool_calls={{id='call',type='function',['function']={name='file_read',arguments='{"path":"a"}'}}}},
    {role='tool',tool_call_id='call',content='result'},
    {role='user',content={{type='image_url',image_url={url='data:image/png;base64,YWJj'}}}},
}
local encoded=history.encode(messages,{[initial]=true},{[transient]=true},'final')
local restored=history.expand({initial,{role='assistant',content='UI-only text',model_history_json=encoded}})
assert(#restored==5 and restored[1].content=='question')
assert(restored[2].reasoning_content=='continuity')
assert(restored[2].tool_calls[1]['function'].arguments=='{"path":"a"}')
assert(restored[3].role=='tool' and restored[3].tool_call_id=='call')
assert(restored[4].content[1].image_url.url=='data:image/png;base64,YWJj')
assert(restored[5].content=='final')
for _,value in ipairs({'{','[]','[1]','[{"role":"system","content":"bad"}]'}) do
    assert(not pcall(history.expand,{{role='assistant',model_history_json=value}}))
end
assert(history.expand({{role='assistant',content='legacy'}})[1].content=='legacy')
assert(history.encode({initial},{[initial]=true},{},'')==nil)
assert(#json.decode(encoded)==4)
local binding=require('agent.siwc_history')
local native=assert(binding.stamp({format='openai_siwc.responses.v1',
    items={{type='reasoning',encrypted_content='fixture-opaque'}},tool_names={}}, 'fixture-account-a'))
local native_encoded=history.encode({{role='assistant',content='native final',responses=native}}, {}, {}, 'native final')
local native_restored=history.expand({{role='assistant',model_history_json=native_encoded}})
assert(#native_restored==1)
assert(native_restored[1].responses.account_id=='fixture-account-a')
assert(native_restored[1].responses.items[1].encrypted_content=='fixture-opaque')
assert(binding.validate(native_restored, 'fixture-account-a')==true)
assert(binding.validate(native_restored, 'fixture-account-b')==nil)
local legacy_native=history.expand({{role='assistant',model_history_json=json.encode({
    {role='assistant',responses={format='openai_siwc.responses.v1',items={},tool_names={}}}})}})
assert(binding.validate(legacy_native, 'fixture-account-a')==nil)
print('Structured history adapter tests passed')
local summary = {role='user', content='compacted state'}
local compacted = history.encode({summary, {role='assistant', content='continued'}}, {}, {}, nil, summary)
local resumed = history.expand({initial, {role='assistant', model_history_json=encoded},
    {role='assistant', model_history_json=compacted}, {role='user', content='next question'}})
assert(#resumed == 3 and resumed[1].content == 'compacted state')
assert(resumed[2].content == 'continued' and resumed[3].content == 'next question')
assert(resumed[1].context_reset == nil, 'local compaction metadata must never reach the provider')

local args = require('agent.tool_arguments')
for _, raw in ipairs({'', '[]', '{"x":01}', '{"x":1,}', '{"x":[1,]}',
    '{"x":-0x2}', '{"x":1,"x":2}', '{"x":"\\ud867"}', '{"x":1e999}'}) do
    assert(not args.decode(raw) and args.replay(raw)=='{}', raw)
end
local quoted = json.encode({command='printf "%s" "a,b"'})
local history_with_bad_args = {{role='assistant', tool_calls={
    {id='bad',type='function',['function']={name='shell',arguments='{"command":"echo "x""}'}},
    {id='good',type='function',['function']={name='shell',arguments=quoted}},
}}, {role='tool',tool_call_id='bad',content='Invalid JSON arguments'},
    {role='tool',tool_call_id='good',content='ok'}}
local repaired=history.expand({{role='assistant',model_history_json=json.encode(history_with_bad_args)}})
assert(repaired[1].tool_calls[1]['function'].arguments=='{}')
assert(repaired[1].tool_calls[2]['function'].arguments==quoted)
assert(repaired[2].tool_call_id=='bad' and repaired[3].tool_call_id=='good')
assert(args.replay('{"x":null,"n":1e+1}')=='{"x":null,"n":1e+1}')

local interrupted=history.expand({
    {role='assistant',model_history_json=json.encode({history_with_bad_args[1], history_with_bad_args[3]})},
    {role='user',content='continue after interruption'},
})
assert(#interrupted==4 and interrupted[2].tool_call_id=='good' and interrupted[2].content=='ok')
assert(interrupted[3].tool_call_id=='bad' and interrupted[3].content:find('Verify the current state',1,true))
assert(interrupted[4].role=='user' and args.replay_history(interrupted)==interrupted)
