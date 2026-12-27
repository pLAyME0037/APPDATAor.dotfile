local lint = require("lint")
local lint_augroup = vim.api.nvim_create_augroup("lint", { clear = true })
local exec_cache = {}

lint.linters_by_ft = {
    javascript = { "biomejs" },
    typescript = { "biomejs" },
    javascriptreact = { "biomejs" },
    typescriptreact = { "biomejs" },
    svelte = { "biomejs" },
    php = { "phpstan" },
}

local function is_jupyter_or_special_buf(bufnr)
    if not vim.api.nvim_buf_is_valid(bufnr) then
        return true
    end
    if vim.bo[bufnr].buftype ~= "" or not vim.bo[bufnr].buflisted then
        return true
    end
    if vim.bo[bufnr].filetype == "ipynb" then
        return true
    end
    local name = vim.api.nvim_buf_get_name(bufnr)
    if name == "" then
        return false
    end
    if name:match("%.ipynb$") or name:match("%.ju%.[^/]+$") then
        return true
    end
    if name:find("/.ipynb.nvim/", 1, true) or name:find("/ipynb.nvim/", 1, true) then
        return true
    end
    return false
end

local function resolve_linter_cmd(name)
    local linter = lint.linters[name]
    if type(linter) == "function" then
        local ok, resolved = pcall(linter)
        if not ok then
            return nil
        end
        linter = resolved
    end
    if type(linter) ~= "table" then
        return nil
    end

    local cmd = linter.cmd
    if type(cmd) == "function" then
        local ok, resolved = pcall(cmd)
        if not ok then
            return nil
        end
        cmd = resolved
    end
    if type(cmd) ~= "string" or cmd == "" then
        return nil
    end
    return cmd
end

local function try_lint_safe(bufnr, notify_missing)
    if is_jupyter_or_special_buf(bufnr) then
        return
    end
    local ft = vim.bo[bufnr].filetype
    local configured = lint.linters_by_ft[ft]
    if type(configured) ~= "table" or #configured == 0 then
        return
    end

    local available = {}
    local missing = {}
    for _, name in ipairs(configured) do
        local cmd = resolve_linter_cmd(name)
		local is_exec = false
		if cmd ~= nil then
			if exec_cache[cmd] == nil then
				exec_cache[cmd] = (vim.fn.executable(cmd) == 1)
			end
			is_exec = exec_cache[cmd]
		end
		if is_exec then
            table.insert(available, name)
        else
            table.insert(missing, name)
        end
    end

    if #available > 0 then
        vim.api.nvim_buf_call(bufnr, function()
            lint.try_lint(available)
        end)
    elseif notify_missing and #missing > 0 then
        vim.notify("Linter not found: " .. table.concat(missing, ", "), vim.log.levels.WARN)
    end
end

vim.api.nvim_create_autocmd({ "BufEnter", "BufWritePost", "InsertLeave" }, {
    group = lint_augroup,
    callback = function(args)
        try_lint_safe(args.buf, false)
    end,
})

vim.keymap.set("n", "<leader>ln", function()
    try_lint_safe(vim.api.nvim_get_current_buf(), true)
end, { desc = "Trigger linting for current file" })

