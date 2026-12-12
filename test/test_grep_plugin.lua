package.path = './?.lua;./?/init.lua;' .. package.path

-- Stub the native runner and workspace so argv construction and result capping
-- stay testable without ripgrep or a real Capstan runtime.
local calls, results = {}, {}

package.loaded['agent.workspace'] = {
	configured_workspace_root = function() return '/repo' end,
	configured_workdir = function() return '/repo/src' end,
	runtime_workdir = function() return '/repo/src' end,
	resolve_path = function(path) return path:sub(1, 1) == '/' and path or '/repo/src/' .. path end,
	normalize_path = function(path, workdir)
		if path:sub(1, 1) == '/' then return path end
		return (workdir or '/repo') .. '/' .. path
	end,
	realpath = function(path) return path end,
	model_path_allowed = function() return true end,
	is_sensitive_path = function(path) return path == '/repo/private.lua' end,
}
permit = {check = function(_, path)
	if path == '/repo/denied.lua' then return 'deny', false end
	return 'allow', false
end}
tools = {
	exec = function(argv, timeout)
		calls[#calls + 1] = { argv = argv, timeout = timeout }
		return table.remove(results, 1)
	end,
}

local plugin = dofile('plugins/grep.lua')

local function run(args, ...)
	for _, result in ipairs({ ... }) do results[#results + 1] = result end
	return plugin.handler({
		tool_args = args,
		replace = function(_, value) return value end,
		error = function(_, err) return nil, err end,
	})
end

local function argv(index)
	return table.concat(calls[index] and calls[index].argv or {}, ' ')
end

local function files(...)
	return { exit = 0, stdout = table.concat({...}, '\0') .. '\0', stderr = '' }
end

-- Files are checked before opening: a directory grant is not a file grant.
local text = assert(run({ pattern = 'sed', include = '*.lua', limit = 2 },
	files('a.lua', 'denied.lua', 'private.lua', 'b.lua', 'c.lua'),
	{ exit = 0, stdout = 'a.lua:1:sed\nb.lua:2:sed\nc.lua:3:sed\n', stderr = '' }))
assert(text == 'a.lua:1:sed\nb.lua:2:sed\n'
	.. '[truncated at 2 matches; narrow path or include, or raise limit]', text)
assert(argv(1) == 'rg --no-config --files --null --glob *.lua -- .', argv(1))
assert(argv(2):find('--regexp sed -- a.lua b.lua c.lua', 1, true), argv(2))
assert(calls[1].timeout == 30 and calls[2].timeout == 30)

-- No matches is a successful, empty result.
calls = {}
assert(run({ pattern = 'absent' }, files('a.lua'), { exit = 1, stdout = '', stderr = '' }) == 'No matches found.')
assert(argv(2):find('--regexp absent', 1, true), argv(2))

-- A missing executable fails closed instead of searching unchecked files.
calls = {}
local missing, _, missing_ok = run({ pattern = 'x', path = 'lib' },
	{ exit = 127, stdout = '', stderr = '' })
assert(missing:find('ripgrep (rg) is required', 1, true) and missing_ok == false)
assert(#calls == 1 and argv(1):find('src/lib', 1, true), argv(1))

-- Search errors surface instead of looking like an empty result.
calls = {}
local ui, _, ok = run({ pattern = 'x' }, files('a.lua'), { exit = 2, stdout = '', stderr = 'regex parse error' })
assert(ui:find('regex parse error', 1, true), ui)
assert(ok == false)

-- Invalid arguments are rejected before any process starts.
calls = {}
local _, err = run({ pattern = '   ' })
assert(err:find('pattern must not be empty', 1, true), err)
_, err = run({ pattern = 'x', limit = 0 })
assert(err:find('limit must be a positive integer', 1, true), err)
_, err = run({ pattern = 'x', limit = 2.5 })
assert(err:find('limit must be a positive integer', 1, true), err)
assert(#calls == 0, 'invalid arguments must not start a process')

-- Secrets are redacted before the model sees matches.
calls = {}
local redacted = assert(run({ pattern = 'TOKEN' }, files('cfg.lua'),
	{ exit = 0, stdout = 'cfg.lua:7:GITHUB_TOKEN=ghp_secretvalue\n', stderr = '' }))
assert(not redacted:find('ghp_secretvalue', 1, true), redacted)

-- Manual /grep <pattern> reuses the same search path.
calls = {}
results = { files('a.lua'), { exit = 1, stdout = '', stderr = '' } }
local manual = plugin.handler({
	args = { 'file_edit' },
	tool_args = nil,
	replace = function(_, value) return value end,
})
assert(manual == 'No matches found.', tostring(manual):sub(1, 40))
assert(argv(2):find('--regexp file_edit', 1, true), argv(2))

-- The schema exposes the Codex-compatible search contract.
local spec = plugin.tool
assert(spec.name == 'grep' and spec.permission == 'file_read')
assert(spec.parameters.required[1] == 'pattern')
assert(spec.parameters.properties.include and spec.parameters.properties.limit)
assert(spec.permission_target({ path = 'src' }) == '/repo/src/src')

print('grep plugin tests passed')
