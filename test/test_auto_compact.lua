-- Offline runtime + genuine SSE: measured occupancy, tool boundaries and persistence.
package.path = './?.lua;' .. package.path
local function noop() end
package.loaded['agent.logging'] = {runtime_log=noop, compact=tostring, safe_error=tostring,
    raw_logging_enabled=function() return false end, debug=noop}
package.loaded['agent.hooks'] = {has=function() return false end, run=function(_, ctx) return ctx end,
    install_config=noop, install_existing_plugins=noop}
package.loaded['agent.mcp'] = {}
package.loaded['agent.ui'] = {append=noop}
package.loaded['agent.tasks'] = {refresh=noop}
local tool_result = 'tool result to preserve'
local available = {{type='function', ['function']={name='probe', parameters={type='object'}}}}
package.loaded['agent.tools'] = {collect=function() return available end, names=function() return 'probe' end,
    handle_tool_calls=function(messages, tools, calls, text, continue)
        messages[#messages+1]={role='assistant',content=text,tool_calls={{id=calls[1].id,
            type='function',['function']={name='probe', arguments='{}'}}}}
        messages[#messages+1]={role='tool',tool_call_id=calls[1].id,content=tool_result}
        continue(messages,tools)
    end}
package.loaded['agent.provider_config'] = {apply_request_options=noop, build=function() return {
    provider='fixture',providers={fixture={model='local',endpoint='https://fixture.invalid',context_limit=131072}}
} end}
package.loaded['agent.models'] = {install_runtime_api=function() capstan.models={} end,profile=noop,
    ensure_context_limit=function(p) return p.context_limit end}
capstan={config={agent={auto_compact_percent=80}},workdir='.',workspace_root='.'}
system_prompt='project instructions'
local displayed={total_tokens=0,context_limit=131072,provider='fixture',model='local'}
agent={set_info=noop,set_profile_info=noop,set_thinking=noop,set_activity=noop,append=noop,
    session_id=function() return 'session' end,get_usage=function() return displayed end,
    set_usage=function(_,_,total,limit) displayed.total_tokens,displayed.context_limit=total,limit end}
local json=require('vendor.rxi.json')
local requests,cancelled={},{}
http={post_stream=function(_,body,_,callback)
    requests[#requests+1]={body=json.decode(body),callback=callback};return #requests
end,cancel=function(id) cancelled[id]=true end}
local runtime=require('agent.runtime')
local function reply(index,text,usage,call)
    local delta={content=text}
    if call then delta.tool_calls={{index=0,id='probe-call',type='function',
        ['function']={name='probe',arguments='{}'}}} end
    requests[index].callback('data: '..json.encode({choices={{delta=delta}},usage=usage})..'\n\n',false)
    requests[index].callback(nil,true)
end
local history,done,result
local function start(extra)
    requests,cancelled={},{}
    done,history,result=0,nil,nil
    local opts={messages={{role='user',content='original exact request'}},silent_tools=true}
    for k,v in pairs(extra or {}) do opts[k]=v end
    return runtime.run(opts,{on_text=noop,on_history=function(value) history=value end,
        on_done=function(value) done=done+1;result=value end})
end
start()
assert(#requests==1 and requests[1].body.tools)
reply(1,'working',{prompt_tokens=122000,completion_tokens=40,total_tokens=122040},true)
assert(#requests==2 and requests[2].body.tools==nil,'compact before the next tool continuation')
assert(requests[2].body.messages[#requests[2].body.messages].content:find('operational handoff',1,true))
assert(agent_root_pending and done==0,'compaction must not release the parent run')
reply(2,'Preserve the tool result and finish the original task')
assert(#requests==3 and requests[3].body.tools,'resume with tools after compact')
local messages=requests[3].body.messages
assert(messages[1].content:find('project instructions',1,true))
assert(messages[#messages].content=='original exact request')
assert(not json.encode(messages):find('context_reset',1,true))
assert(displayed.total_tokens<104857,'clear the stale 99% display after success')
reply(3,'finished',{prompt_tokens=500,completion_tokens=10,total_tokens=510})
assert(done==1 and result.ok and not agent_root_pending)
local restored=require('agent.history').expand({{role='user',content='stale old transcript'},
    {role='assistant',model_history_json=history}})
assert(restored[1].content:find('Previous conversation was compacted',1,true))
assert(not json.encode(restored):find('stale old transcript',1,true))

-- A new conversation has no earlier history to compact.
displayed.total_tokens=0
start({system_prompt=string.rep('x',450000)})
assert(#requests==1 and requests[1].body.tools)
reply(1,'finished')
assert(done==1 and result.ok)

-- An oversized tool result still permits a bounded summary request.
displayed.total_tokens=0
tool_result='recent file and error details: ' .. string.rep('данные ', 60000)
start()
reply(1,'working',{prompt_tokens=122000,total_tokens=122040},true)
assert(#requests==2 and requests[2].body.tools==nil)
local compact=requests[2].body
local excerpt=compact.messages[#compact.messages].content
assert(excerpt:find('recent file and error details',1,true))
assert(excerpt:find('original exact request',1,true))
assert(excerpt:find('Some history was omitted',1,true))
assert(utf8.len(excerpt) and #json.encode(compact.messages)+compact.max_tokens<131072)
assert(compact.messages[#compact.messages-1].role=='system')
reply(2,'bounded summary')
assert(requests[3].body.messages[#requests[3].body.messages].content=='original exact request')
reply(3,'finished')
assert(done==1 and result.ok)
tool_result='tool result to preserve'

-- Restored native counters trigger compaction despite a tiny local estimate.
displayed.total_tokens=130277
start()
assert(#requests==1 and requests[1].body.tools==nil)
reply(1,'recovered state')
assert(#requests==2 and requests[2].body.tools)
reply(2,'recovered')
assert(done==1 and result.ok)

-- Older saved sessions have counters but no provider/model usage metadata.
displayed.total_tokens,displayed.provider,displayed.model=130277,nil,nil
start();assert(requests[1].body.tools==nil)
reply(1,'restored session summary');reply(2,'continued restored session')
assert(done==1 and result.ok)
displayed.provider,displayed.model='fixture','local'

-- Hooks cannot give the summarizer model tools or start completion review.
local hook_run = package.loaded['agent.hooks'].run
package.loaded['agent.hooks'].run = function(name, ctx)
    if ctx.run and ctx.run.purpose == 'compaction' then
        if name == 'before_tools' then ctx.tools = available end
        if name == 'before_request' then ctx.request.tools = available; ctx.request.tool_choice='auto' end
    end
    return ctx
end
displayed.total_tokens=130277
start();assert(requests[1].body.tools==nil and requests[1].body.tool_choice==nil)
reply(1,'tool-free summary');reply(2,'finished after safe summary')
assert(done==1 and result.ok)
package.loaded['agent.hooks'].run = hook_run

-- An unrelated model's counters and disabled compaction must not trigger it.
displayed.total_tokens,displayed.model=130277,'other'
start();assert(requests[1].body.tools);reply(1,'done')
displayed.model='local';displayed.total_tokens=130277
capstan.config.agent.auto_compact_percent=0
start();assert(requests[1].body.tools);reply(1,'done')
capstan.config.agent.auto_compact_percent=80

-- Failure preserves the original context and never sends an oversized continuation.
displayed.total_tokens=130277
start();reply(1,'   ')
assert(done==1 and result.ok==false and #requests==1)
assert(not history or not history:find('context_reset',1,true))

-- A summary that cannot free enough space must not overwrite original history.
displayed.total_tokens=130277
start();reply(1,string.rep('x',450000))
assert(done==1 and result.ok==false and #requests==1)
assert(not history or not history:find('context_reset',1,true))

-- Cancelling the parent cancels the compact request and ignores its late summary.
displayed.total_tokens=130277
local _,_,cancel=start()
assert(#requests==1 and requests[1].body.tools==nil)
cancel();agent_background_poll()
assert(done==1 and not result.ok and result.cancelled and result.error=='cancelled' and cancelled[1])
reply(1,'late summary')
assert(done==1 and #requests==1)
print('Automatic compaction: measured usage, continuation, persistence, failure and cancellation passed')
