local opts = { noremap = true, silent = true }

vim.g.mapleader = " "
vim.g.maplocalleader = " "

vim.keymap.set("v", "J", ":m '>+1<CR>gv=gv")
vim.keymap.set("v", "K", ":m '<-2<CR>gv=gv")

vim.keymap.set("i", "jk", "<Esc>")
vim.keymap.set("n", "J", "mzJ`z")

vim.keymap.set("n", "[d", function()
    vim.diagnostic.jump({ count = -vim.v.count1, float = true })
end, opts)
vim.keymap.set("n", "]d", function()
    vim.diagnostic.jump({ count = vim.v.count1, float = true })
end, opts)

vim.keymap.set("n", "<C-d>", "<C-d>zz")
vim.keymap.set("n", "<C-u>", "<C-u>zz")
vim.keymap.set("n", "<C-s>", ":wa<CR>")

vim.keymap.set("n", "n", "nzzzv")
vim.keymap.set("n", "N", "Nzzzv")

vim.keymap.set("v", "<", "<gv", opts)
vim.keymap.set("v", ">", ">gv", opts)

vim.keymap.set("n", "=ap", "ma=ap'a")
vim.keymap.set("n", "<leader>cgn", "*#cgn")
vim.keymap.set("n", "tuc", "gUw")
vim.keymap.set("n", "tlc", "guw")


vim.keymap.set("n", "gd", "<C-]>", { desc = "Tags: Jump to Definition" })
vim.keymap.set("n", "gD", "g<C-]>", { desc = "Tags: Select Definition" })

vim.keymap.set("n", "<leader>pv", vim.cmd.Ex)
vim.keymap.set("n", "<leader>lt", function()
    vim.cmd([[ PlenaryBustedFile % ]])
end)
vim.api.nvim_set_keymap("n", "<leader>tf", "<Plug>PlenaryTestFile", { noremap = false, silent = false })

vim.keymap.set("n", "<leader>tn", "<cmd>set number!<cr>", { desc = "Toggle line numbers" })

vim.keymap.set("n", "<leader>a", "mzggVG")

-- vim.keymap.set({ "n", "v" }, "<leader>y", [["+y]])
-- vim.keymap.set("n", "<leader>Y", [["+Y]])
-- vim.keymap.set("x", "<leader>p", [["_dP]])
-- vim.keymap.set("v", "p", '"_dP', opts)

vim.keymap.set({ "n", "v" }, "<leader>D", '"_d', { desc = "Delete to blackhole register" })

vim.keymap.set("n", "<M-w>", "<C-w>w", { desc = "Cycle Split Windows" })

vim.keymap.set("n", "<leader>pb", "<C-^>", { desc = "Switch to Previous Buffer" })

vim.keymap.set("n", "<leader>k", "<cmd>lnext<CR>zz", { desc = "Location list next" })
vim.keymap.set("n", "<leader>j", "<cmd>lprevious<CR>zz", { desc = "Location list prev" })

vim.keymap.set("n", "<leader>ls", "<cmd>!pwd && ls -laFh --group-directories-first<CR>g<", { silent = true })
vim.keymap.set("n", "<leader>lc", function() print(vim.fn.expand("%:p:h")) end, { silent = true })
vim.keymap.set("n", "<leader>nl", "081lF i<CR><Esc>0<<i  <Esc>")

vim.keymap.set("n", "<leader>sv", "<C-w>v", { desc = "Split window vertically." })
vim.keymap.set("n", "<leader>sh", "<C-w>s", { desc = "Split window horizontally." })
vim.keymap.set("n", "<leader>se", "<C-w>=", { desc = "Make split equal size." })

local mc_ns = vim.api.nvim_create_namespace("nvim.multicursor")

vim.keymap.set("n", "<C-c>", function()
    if #vim.api.nvim_buf_get_extmarks(0, mc_ns, 0, -1, { limit = 1 }) > 0 then
        vim.api.nvim_buf_clear_namespace(0, mc_ns, 0, -1)
    else
        vim.cmd("nohlsearch")
    end
end, { silent = true, desc = "Clear hl; exit mc if active" })

vim.keymap.set("n", "<leader>chx", function()
    if vim.bo.buftype ~= "" then
        vim.notify("Cannot chmod non-file buffer", vim.log.levels.WARN)
        return
    end
    local path = vim.api.nvim_buf_get_name(0)
    if path == "" then
        vim.notify("Save buffer before chmod +x", vim.log.levels.WARN)
        return
    end
    local uv = vim.uv
    if uv == nil then
        uv = vim.loop
    end
    local stat = uv.fs_stat(path)
    if stat == nil or type(stat.mode) ~= "number" then
        vim.notify("Failed to stat: " .. path, vim.log.levels.ERROR)
        return
    end
    local new_mode = bit.bor(stat.mode, 64)
    if bit.band(stat.mode, 32) ~= 0 then
        new_mode = bit.bor(new_mode, 8)
    end
    if bit.band(stat.mode, 4) ~= 0 then
        new_mode = bit.bor(new_mode, 1)
    end
    local ok, err = uv.fs_chmod(path, new_mode)
    if not ok then
        vim.notify("chmod failed: " .. tostring(err), vim.log.levels.ERROR)
        return
    end
    vim.notify("chmod +x: " .. vim.fn.fnamemodify(path, ":t"), vim.log.levels.INFO)
end, { silent = true, desc = "Make current file executable" })

vim.keymap.set("n", "<leader>fp", function()
    local filePath = vim.fn.expand("%:~")
    vim.fn.setreg("+", filePath)
    print("File path copied to clipboard: " .. filePath)
end, { desc = "Copy file path to clipboard." })

vim.keymap.set("n", "<leader>fe", function()
	local fp = vim.fn.expand("%:p")
	if fp == "" then
		vim.notify("Save buffer before opening in emacs", vim.log.levels.WARN)
		return
	end
	vim.system({ "emacs", fp }, { detach = true })
end, { desc = "Open file in emacs." })

vim.keymap.set("n", "<leader>u", function()
    vim.cmd.packadd("nvim.undotree")
    require("undotree").open()
end, { desc = "Toggle builtin undo tree." })

vim.keymap.set("n", "<leader>jee", "oif err != nil {<CR>}<Esc>Oreturn err<Esc>")
vim.keymap.set("n", "<leader>jea", 'oassert.NoError(err, "")<Esc>F";a')
vim.keymap.set("n", "<leader>jef", 'oif err != nil {<CR>}<Esc>Olog.Fatalf("error: %s\\n", err.Error())<Esc>jj')
vim.keymap.set("n", "<leader>jel", 'oif err != nil {<CR>}<Esc>O.logger.Error("error", "error", err)<Esc>F.;i')
vim.keymap.set("n", "<leader>hit", "o<html_tag><CR></html_tag><Esc>k$b*#cgn")
vim.keymap.set("n", "<leader>cmf", "o#if 0<CR>#else<CR>#endif<Esc>")

-- ============================================================================
-- Scope jk to normal mode
-- ============================================================================
local term_jk_group = vim.api.nvim_create_augroup("ScopedTermExit", { clear = true })
local skip_term_filetypes = {
    ["snacks_terminal"] = true,
    ["dap-view-term"]   = true,
    ["dap-repl"]        = true,
}
local skip_term_cmds = {
    ["lazygit"]    = true,
    ["lazydocker"] = true,
    ["gitui"]      = true,
    ["tig"]        = true,
    ["fzf"]        = true,
    ["btop"]       = true,
    ["htop"]       = true,
    ["top"]        = true,
    ["nvim"]       = true,
    ["vim"]        = true,
    ["vi"]         = true,
    ["nano"]       = true,
    ["less"]       = true,
    ["more"]       = true,
    ["man"]        = true,
    ["yazi"]       = true,
    ["ranger"]     = true,
    ["mc"]         = true,
    ["ncdu"]       = true,
    ["nmtui"]      = true,
    ["alsamixer"]  = true,
}

vim.api.nvim_create_autocmd("TermOpen", {
    group = term_jk_group,
    pattern = "*",
    callback = function(args)
        local buf = args.buf
        if not vim.api.nvim_buf_is_valid(buf) then
            return
        end
        if skip_term_filetypes[vim.bo[buf].filetype] then
            return
        end

        local buf_name = vim.api.nvim_buf_get_name(buf)
        local cmd_part = buf_name:match("^term://.-//%d+:(.+)$")
        if cmd_part ~= nil then
            local first_tok = cmd_part:match("^%S+")
            if first_tok ~= nil then
                local prog = vim.fs.basename(first_tok):lower()
                if skip_term_cmds[prog] then
                    return
                end
            end
        end

        vim.keymap.set("t", "jk", "<C-\\><C-n>", {
            buffer  = buf,
            noremap = true,
            silent  = true,
            desc    = "Exit terminal mode",
        })

        vim.schedule(function()
            if not vim.api.nvim_buf_is_valid(buf) then
                return
            end
            if skip_term_filetypes[vim.bo[buf].filetype] then
                pcall(vim.keymap.del, "t", "jk", { buffer = buf })
            end
        end)
    end,
})

-- ============================================================================
-- tmux 
-- ============================================================================
vim.keymap.set("n", "<C-f>", "<cmd>silent !tmux neww tmux-sessionizer<CR>")
vim.keymap.set("n", "<M-h>", "<cmd>silent !tmux-sessionizer -s 0 --vsplit<CR>")
vim.keymap.set("n", "<M-H>", "<cmd>silent !tmux neww tmux-sessionizer -s 0<CR>")

local tmux_dirs = {
    h = "L",
    j = "D",
    k = "U",
    l = "R",
}

local function try_tmux(dir)
    local orig = vim.fn.winnr()
    vim.cmd("wincmd " .. dir)
    if vim.fn.winnr() == orig then
        if vim.env.TMUX == nil or vim.env.TMUX == "" then
            return
        end
        local tmux_flag = tmux_dirs[dir]
        if tmux_flag ~= nil then
            vim.system({ "tmux", "select-pane", "-" .. tmux_flag })
        end
    end
end

local function try_quickfix_or_tmux(dir)
    local qf = vim.fn.getqflist({ size = 0 })
    local qfsize = 0
    if type(qf) == "table" and type(qf.size) == "number" then
        qfsize = qf.size
    end

    if qfsize > 0 then
        local cmd = "cnext"
        if dir == "j" then
            cmd = "cprev"
        end
        local ok = pcall(vim.cmd, cmd)
        if ok then
            vim.cmd("normal! zz")
            return
        end
    end

    try_tmux(dir)
end

-- Window navigation & Tmux integration
vim.keymap.set("n", "<C-h>", function() try_tmux("h") end, { desc = "Window left / Tmux left" })
vim.keymap.set("n", "<C-l>", function() try_tmux("l") end, { desc = "Window right / Tmux right" })
vim.keymap.set("n", "<C-j>", function() try_quickfix_or_tmux("j") end, { desc = "QF prev / Window down / Tmux down" })
vim.keymap.set("n", "<C-k>", function() try_quickfix_or_tmux("k") end, { desc = "QF next / Window up / Tmux up" })

-- ============================================================================
-- Yank keep column on Paste 
-- ============================================================================
local pending_yank = nil
local yank_keep_group = vim.api.nvim_create_augroup("KeepCursorOnYank", { clear = true })

local function save_yank_cursor(keys)
    local win = vim.api.nvim_get_current_win()
    local pos = vim.api.nvim_win_get_cursor(win)
    local mode = vim.api.nvim_get_mode().mode
    local mode_prefix = mode:sub(1, 1)
    if mode_prefix == "v" or mode_prefix == "V" or mode_prefix == "\22" then
        local anchor = vim.fn.getpos("v")
        if type(anchor) == "table" and anchor[2] ~= nil and anchor[2] >= 1 then
            local col = 0
            if anchor[3] ~= nil and anchor[3] > 1 then
                col = anchor[3] - 1
            end
            pos = { anchor[2], col }
        end
    end
    pending_yank = {
        win = win,
        buf = vim.api.nvim_win_get_buf(win),
        pos = pos,
    }
    return keys
end

vim.api.nvim_create_autocmd("TextYankPost", {
    group = yank_keep_group,
    callback = function()
        if pending_yank == nil then
            return
        end
        if vim.v.event.operator ~= "y" then
            return
        end
        local saved = pending_yank
        pending_yank = nil
        local cur_win = vim.api.nvim_get_current_win()
        if cur_win == saved.win and vim.api.nvim_win_get_buf(cur_win) == saved.buf then
            pcall(vim.api.nvim_win_set_cursor, cur_win, saved.pos)
        end
    end,
})

vim.api.nvim_create_autocmd({ "CursorHold", "InsertEnter" }, {
    group = yank_keep_group,
    callback = function()
        pending_yank = nil
    end,
})

local function paste_keep_col(cmd, is_visual)
    local win = vim.api.nvim_get_current_win()
    local prev_pos = vim.api.nvim_win_get_cursor(win)
    local prev_virtcol = vim.fn.virtcol(".")

    if is_visual then
        local mode = vim.api.nvim_get_mode().mode
        local mode_prefix = mode:sub(1, 1)
        if mode_prefix == "v" or mode_prefix == "V" or mode_prefix == "\22" then
            local anchor = vim.fn.getpos("v")
            if type(anchor) == "table" and anchor[2] ~= nil and anchor[2] >= 1 then
                local col = 0
                if anchor[3] ~= nil and anchor[3] > 1 then
                    col = anchor[3] - 1
                end
                prev_pos = { anchor[2], col }
            end
            local vcol = vim.fn.virtcol("v")
            if type(vcol) == "number" and vcol >= 1 then
                prev_virtcol = vcol
            end
        end
    end

    local reg = vim.v.register
    if reg == nil or reg == "" then
        reg = '"'
    end
    local reg_info = vim.fn.getreginfo(reg)
    if type(reg_info) ~= "table" or type(reg_info.regcontents) ~= "table" or #reg_info.regcontents == 0 then
        return
    end
    local count = vim.v.count1
    local tick_before = vim.api.nvim_buf_get_changedtick(0)

    local prefix = ""
    local paste_cmd = cmd
    if is_visual then
        local esc = vim.api.nvim_replace_termcodes("<Esc>", true, false, true)
        vim.api.nvim_feedkeys(esc, "nx", false)
        prefix = "gv"
        paste_cmd = "P"
    end

    if reg == "=" then
        local raw_expr = vim.fn.getreg("=", 1)
        if type(raw_expr) ~= "string" or raw_expr == "" then
            return
        end
        local safe_expr = raw_expr:gsub("[\r\n]", " ")
        pcall(vim.cmd, {
            cmd = "normal",
            bang = true,
            args = { prefix .. count .. '"=' .. safe_expr .. "\r" .. paste_cmd },
        })
    else
        pcall(vim.cmd, {
            cmd = "normal",
            bang = true,
            args = { prefix .. count .. '"' .. reg .. paste_cmd },
        })
    end

    local tick_after = vim.api.nvim_buf_get_changedtick(0)
    if tick_after == tick_before then
        pcall(vim.api.nvim_win_set_cursor, win, prev_pos)
        return
    end

    if is_visual or reg_info.regtype == "V" then
        local target_line = prev_pos[1]
        if not is_visual then
            local mark = vim.api.nvim_buf_get_mark(0, "[")
            if mark[1] ~= nil and mark[1] >= 1 then
                target_line = mark[1]
            end
        end

        local line_count = vim.api.nvim_buf_line_count(0)
        if target_line < 1 then
            target_line = 1
        end
        if target_line > line_count then
            target_line = line_count
        end

        pcall(vim.api.nvim_win_set_cursor, win, { target_line, 0 })
        if prev_virtcol > 1 then
            pcall(vim.cmd, "normal! " .. prev_virtcol .. "|")
        end
    end
end

vim.keymap.set("n", "p", function() paste_keep_col("p", false) end, {
    noremap = true, silent = true,
    desc = "Paste below and keep column"
})
vim.keymap.set("n", "P", function() paste_keep_col("P", false) end, {
    noremap = true, silent = true,
    desc = "Paste above and keep column"
})
vim.keymap.set("x", "<leader>p", function() paste_keep_col("P", true) end, {
    noremap = true, silent = true,
    desc = "Visual paste blackhole and keep column"
})
vim.keymap.set("x", "p", function() paste_keep_col("P", true) end, {
    noremap = true, silent = true,
    desc = "Visual paste blackhole and keep column"
})
vim.keymap.set({ "n", "x" }, "y", function() return save_yank_cursor("y") end, {
    expr = true, noremap = true,
    desc = "Yank and keep cursor"
})
vim.keymap.set("n", "Y", function() return save_yank_cursor("Y") end, {
    expr = true, noremap = true,
    desc = "Yank EOL and keep cursor"
})
vim.keymap.set({ "n", "x" }, "<leader>y", function() return save_yank_cursor('"+y') end, {
    expr = true, noremap = true,
    desc = "Clipboard yank and keep cursor"
})
vim.keymap.set("n", "<leader>Y", function() return save_yank_cursor('"+Y') end, {
    expr = true, noremap = true,
    desc = "Clipboard yank EOL and keep cursor"
})

-- ============================================================================
-- Spilt Window Buffer & Resize
-- ============================================================================
vim.keymap.set("n", "<leader>sm", function()
    local cur_win = vim.api.nvim_get_current_win()
    local zoom_state = vim.t.split_zoom_state
    if type(zoom_state) == "table" and zoom_state.win == cur_win then
        if vim.api.nvim_win_resize ~= nil then
            local w = -1
            local h = -1
            if zoom_state.width then
                w = zoom_state.width
            end
            if zoom_state.height then
                h = zoom_state.height
            end
            pcall(vim.api.nvim_win_resize, cur_win, w, h)
        else
            if zoom_state.width then
                pcall(vim.api.nvim_win_set_width, cur_win, zoom_state.width)
            end
            if zoom_state.height then
                pcall(vim.api.nvim_win_set_height, cur_win, zoom_state.height)
            end
        end
        vim.t.split_zoom_state = nil
    else
        vim.t.split_zoom_state = {
            win = cur_win,
            width = vim.api.nvim_win_get_width(cur_win),
            height = vim.api.nvim_win_get_height(cur_win),
        }
        vim.cmd("wincmd |")
        vim.cmd("wincmd _")
    end
end, { desc = "Toggle split zoom." })

local function resize_split(count, op)
    local times = 5
    if count > 0 then
        times = count
    end
	if op == "inc_h" then
		vim.cmd(tostring(times) .. "wincmd +")
	elseif op == "dec_h" then
		vim.cmd(tostring(times) .. "wincmd -")
	elseif op == "inc_w" then
		vim.cmd(tostring(times) .. "wincmd >")
	elseif op == "dec_w" then
		vim.cmd(tostring(times) .. "wincmd <")
    end
end

vim.keymap.set("n", "<leader>s]", function() resize_split(vim.v.count, "inc_h") end, { desc = "Increase split height." })
vim.keymap.set("n", "<leader>s[", function() resize_split(vim.v.count, "dec_h") end, { desc = "Decrease split height." })
vim.keymap.set("n", "<leader><", function() resize_split(vim.v.count, "inc_w") end, { desc = "Increase split width." })
vim.keymap.set("n", "<leader>>", function() resize_split(vim.v.count, "dec_w") end, { desc = "Decrease split width." })

-- ============================================================================
-- Align Pattern
-- ============================================================================
local function align_to_char()
    local function exit_visual()
        local esc = vim.api.nvim_replace_termcodes("<Esc>", true, false, true)
        vim.api.nvim_feedkeys(esc, "nx", false)
    end

    local start_line = vim.fn.getpos("v")[2]
    local end_line = vim.fn.getpos(".")[2]
    if start_line > end_line then
        start_line, end_line = end_line, start_line
    end

    local sentinel = "__ALIGN_CANCEL__"
    local char = vim.fn.input({
        prompt = "Align to character: ",
        cancelreturn = sentinel,
    })
    if char == sentinel or char == "" then
        exit_visual()
        return
    end

    local lines = vim.api.nvim_buf_get_lines(0, start_line - 1, end_line, false)

    local max_width = 0
    local parsed = {}
    for idx, line in ipairs(lines) do
        local pos = line:find(char, 1, true)
        if pos then
            local before = line:sub(1, pos - 1):gsub("%s+$", "")
            local after = line:sub(pos)
            local width = vim.fn.strdisplaywidth(before)
            if width > max_width then
                max_width = width
            end
            parsed[idx] = { before = before, after = after, width = width }
        end
    end

    local sep_space = 1
    if max_width == 0 then
        sep_space = 0
    end

    local new_lines = {}
    for idx, line in ipairs(lines) do
        local item = parsed[idx]
        if item ~= nil then
            local padding = string.rep(" ", math.max(0, max_width - item.width + sep_space))
            table.insert(new_lines, item.before .. padding .. item.after)
        else
            table.insert(new_lines, line)
        end
    end

    vim.api.nvim_buf_set_lines(0, start_line - 1, end_line, false, new_lines)
    exit_visual()
end

vim.keymap.set("x", "<leader>a=", align_to_char, { desc = "Align selection to char" })

-- ============================================================================
-- Show Definition without LSP
-- ============================================================================
local function unescape_ctag_pattern(raw_cmd)
    local pat = raw_cmd
    if pat:sub(1, 1) == "/" then
        pat = pat:gsub("^/%^?", ""):gsub("%$?/$", "")
    elseif pat:sub(1, 1) == "?" then
        pat = pat:gsub("^%?%^?", ""):gsub("%$?%?$", "")
    end
    pat = pat:gsub("\\/", "/"):gsub("\\%?", "?"):gsub("\\\\", "\\")
    return pat
end

local function extract_tag_snippet(tag, max_lines, file_cache)
    local target_path = vim.fs.normalize(tag.filename)
	local file_lines = nil
	if file_cache ~= nil then
		file_lines = file_cache[target_path]
	end
	if file_lines == nil then
		if vim.fn.filereadable(target_path) ~= 1 then
			if file_cache ~= nil then
				file_cache[target_path] = false
			end
			return nil
		end
		file_lines = vim.fn.readfile(target_path)
		if file_cache ~= nil then
			file_cache[target_path] = file_lines
		end
	end
	if file_lines == false or #file_lines == 0 then
        return nil
    end

    local target_line = nil

    if tag.cmd ~= nil then
        local raw_cmd = tag.cmd
        if raw_cmd:match("^%d+$") then
            target_line = tonumber(raw_cmd)
        else
            local pat = unescape_ctag_pattern(raw_cmd)
            if pat ~= "" then
                for idx, line in ipairs(file_lines) do
                    if line:find(pat, 1, true) then
                        target_line = idx
                        break
                    end
                end
            end
        end
    end

    if target_line == nil then
        return nil
    end

    -- 1. Scan backward for doc comments (up to 6 lines)
    local doc_start = target_line
    for i = target_line - 1, math.max(1, target_line - 6), -1 do
        local trimmed = vim.trim(file_lines[i])
        local is_comment = false
        if trimmed:match("^//") then is_comment = true end
        if trimmed:match("^/%*") then is_comment = true end
        if trimmed:match("^%*") then is_comment = true end
        if trimmed:match("^#") then is_comment = true end
        if trimmed:match('^"""') then is_comment = true end
        if trimmed:match("^'''") then is_comment = true end
        if trimmed:match("^%-%-") then is_comment = true end

        if is_comment then
            doc_start = i
        else
            break
        end
    end

    -- 2. Scan forward for full signature ending at { or ; or : (up to max_lines)
    local code_end = target_line
    local limit = math.min(#file_lines, target_line + max_lines)
    for j = target_line, limit do
        code_end = j
        local line = file_lines[j]
        if line:find("{", 1, true) then break end
        if line:find(";", 1, true) then break end
        if line:match(":%s*$") then break end
    end

    local snippet = {}
    for k = doc_start, code_end do
        table.insert(snippet, file_lines[k])
    end
    return snippet
end

local function rank_tag(tag, cur_file, cur_ext)
    local score = 0
    local tag_abs = vim.fn.fnamemodify(tag.filename, ":p")
    local tag_norm = vim.fs.normalize(vim.uv.fs_realpath(tag_abs) or tag_abs)

    -- Highest priority: defined in this very file
    if tag_norm == cur_file then
        score = score + 100
    end

    -- High priority: same file extension
    local tag_ext = vim.fn.fnamemodify(tag_norm, ":e")
    if tag_ext ~= "" and tag_ext == cur_ext then
        score = score + 40
    end

    -- Penalize test files, vendor, node_modules
    if tag_norm:find("/test") or tag_norm:find("_test") then
        score = score - 20
    end
    if tag_norm:find("node_modules") or tag_norm:find("vendor") then
        score = score - 50
    end

    return score
end

local man_fallback_filetypes = {
    c      = true,
    cpp    = true,
    objc   = true,
    objcpp = true,
    sh     = true,
    bash   = true,
    zsh    = true,
    man    = true,
    vim    = true,
    help   = true,
    lua    = true,
    make   = true,
    awk    = true,
    sed    = true,
}

local function show_hover_or_tag()
    local bufnr = vim.api.nvim_get_current_buf()

    -- 1. Try active LSP hover (supports static + dynamic capabilities)
    local clients = vim.lsp.get_clients({ bufnr = bufnr })
    local has_hover = false
    for _, client in ipairs(clients) do
        if client:supports_method("textDocument/hover", bufnr) then
            has_hover = true
            break
        end
    end

    if has_hover then
        vim.lsp.buf.hover()
        return
    end

    -- 2. Try ctags lookup
    local cword = vim.fn.expand("<cword>")
    if cword == "" then
        return
    end

    local cur_ft = vim.bo[bufnr].filetype
    local function fallback_keywordprg()
        if man_fallback_filetypes[cur_ft] then
            pcall(vim.cmd, "normal! K")
        end
    end

    local escaped_cword = vim.fn.escape(cword, "\\/.*$^~[]")
    local raw_tags = vim.fn.taglist("^" .. escaped_cword .. "$")
    if #raw_tags == 0 then
        fallback_keywordprg()
        return
    end

    local raw_cur_file = vim.api.nvim_buf_get_name(bufnr)
    local cur_file = vim.fs.normalize(vim.uv.fs_realpath(raw_cur_file) or raw_cur_file)
    local cur_ext = vim.fn.expand("%:e")
    if cur_ft == "" then
        cur_ft = "text"
    end

    -- Rank tags by relevance
    for _, tag in ipairs(raw_tags) do
        tag.score = rank_tag(tag, cur_file, cur_ext)
    end

    table.sort(raw_tags, function(a, b)
        return a.score > b.score
    end)

    local lines = {}
    local seen_locations = {}
    local file_cache = {}
    local shown_count = 0

    for _, tag in ipairs(raw_tags) do
        local loc_key = tag.filename .. ":" .. tostring(tag.cmd)
        if not seen_locations[loc_key] then
            seen_locations[loc_key] = true

            local snippet = extract_tag_snippet(tag, 8, file_cache)
            local kind = tag.kind
            if kind == nil or kind == "" then
                kind = "definition"
            end

            local rel_path = vim.fn.fnamemodify(tag.filename, ":~:.")
            table.insert(lines, "#### [" .. kind .. "] `" .. rel_path .. "`")

            if snippet ~= nil and #snippet > 0 then
                table.insert(lines, "```" .. cur_ft)
                for _, s_line in ipairs(snippet) do
                    table.insert(lines, s_line)
                end
                table.insert(lines, "```")
            elseif tag.cmd ~= nil then
                local clean_cmd = vim.trim(unescape_ctag_pattern(tag.cmd))
                table.insert(lines, "```" .. cur_ft)
                table.insert(lines, clean_cmd)
                table.insert(lines, "```")
            end
            table.insert(lines, "")

            shown_count = shown_count + 1
            if shown_count >= 3 then
                break
            end
        end
    end

    if #lines == 0 then
        fallback_keywordprg()
        return
    end

    vim.lsp.util.open_floating_preview(lines, "markdown", {
        border = "rounded",
        focus = false,
        max_width = 80,
    })
end

vim.keymap.set("n", "K", show_hover_or_tag, { desc = "Hover doc (LSP or accurate ctags preview)" })

