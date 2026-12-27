local M = {}

local function get_home_dir()
	return vim.fs.normalize(vim.fn.expand("~"))
end

function M.find_project_root(start, markers)
	if type(start) ~= "string" or start == "" then
		return nil, nil
	end
	local home_dir = get_home_dir()
	local d = vim.fs.normalize(start)
	local marker_list = markers or {}

	while true do
		if d == home_dir or d == "/" then
			break
		end

		for _, m in ipairs(marker_list) do
			if vim.fn.filereadable(d .. "/" .. m) == 1 then
				return d, m
			end
		end

		if vim.fn.isdirectory(d) == 1 then
			for name, ftype in vim.fs.dir(d) do
				if ftype == "file" or ftype == "link" then
					if vim.endswith(name, ".csproj") and vim.fn.filereadable(d .. "/" .. name) == 1 then
						return d, "*.csproj"
					end
				end
			end
		end

		local parent = vim.fn.fnamemodify(d, ":h")
		if parent == d then
			break
		end
		d = parent
	end

	return nil, nil
end

function M.split_shell_args(raw)
	if type(raw) ~= "string" then
		return {}, nil
	end
	local args = {}
	local current = {}
	local in_single = false
	local in_double = false
	local escaped = false
	local has_token = false

	for i = 1, #raw do
		local ch = raw:sub(i, i)
		if escaped then
			table.insert(current, ch)
			escaped = false
			has_token = true
		elseif ch == "\\" and not in_single then
			escaped = true
			has_token = true
		elseif ch == "'" and not in_double then
			in_single = not in_single
			has_token = true
		elseif ch == '"' and not in_single then
			in_double = not in_double
			has_token = true
		elseif ch:match("%s") and not in_single and not in_double then
			if has_token then
				table.insert(args, table.concat(current))
				current = {}
				has_token = false
			end
		else
			table.insert(current, ch)
			has_token = true
		end
	end

	if in_single or in_double or escaped then
		return nil, "Unterminated quote or trailing escape in arguments"
	end

	if has_token then
		table.insert(args, table.concat(current))
	end

	return args, nil
end

function M.expand_leading_tabs(line, tabstop)
	local ts = tabstop
	if type(ts) ~= "number" or ts <= 0 then
		ts = 4
	end
	local out = {}
	local col = 0
	local idx = 1
	while idx <= #line do
		local ch = line:sub(idx, idx)
		if ch == "\t" then
			local spaces = ts - (col % ts)
			table.insert(out, string.rep(" ", spaces))
			col = col + spaces
		elseif ch == " " then
			table.insert(out, ch)
			col = col + 1
		else
			table.insert(out, line:sub(idx))
			break
		end
		idx = idx + 1
	end
	return table.concat(out)
end

return M
