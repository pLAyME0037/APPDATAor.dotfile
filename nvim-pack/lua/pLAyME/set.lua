vim.g.netrw_banner = 0
-- vim.g.netrw_sort_sequence = [[[\/]\($\|\s\),[\/]$,*]]
-- vim.g.netrw_sort_by = "name"
-- vim.g.netrw_sort_options = "i"
-- vim.g.netrw_liststyle = 1
vim.opt.guicursor = "n-v-c:block,i-ci:ver25"

vim.opt.tags = "./tags;,tags;"

vim.opt.nu = true
vim.opt.relativenumber = false

vim.opt.tabstop = 4
vim.opt.softtabstop = 4
vim.opt.shiftwidth = 4
vim.opt.expandtab = true

vim.opt.smartindent = true
vim.opt.autoindent = true

vim.opt.cursorline = true
-- vim.api.nvim_set_hl(0, "Cursorline", { bg = "#292e42" })

vim.opt.wrap = true
vim.opt.breakindent = true
vim.opt.showbreak = "↳ "

vim.opt.swapfile = false
vim.opt.backup = false
vim.opt.undofile = true
do
    local home = vim.env.HOME
    if home == nil or home == "" then
        home = vim.fn.expand("~")
    end
    local undo_dir = home .. "/.nvim/undodir" -- for Unix
    if vim.fn.isdirectory(undo_dir) == 0 then
        vim.fn.mkdir(undo_dir, "p")
    end
    vim.opt.undodir = undo_dir
end
-- vim.opt.undodir = vim.fn.stdpath("data") .. "/undodir" -- for Windows
vim.g.sqlite_clib_path = "/usr/lib/x86_64-linux-gnu/libsqlite3.so"
vim.opt.clipboard = "unnamedplus"

vim.opt.inccommand = "split"
vim.opt.ignorecase = true
vim.opt.smartcase = true

vim.opt.hlsearch = true
vim.opt.incsearch = true

vim.opt.termguicolors = true
vim.opt.background = "dark"

vim.opt.scrolloff = 8
vim.opt.signcolumn = "yes"

vim.opt.backspace = { "start", "eol", "indent" }

vim.opt.splitright = true
vim.opt.splitbelow = true

vim.opt.isfname:append("@-@")
vim.opt.updatetime = 250
vim.opt.colorcolumn = "80"

vim.opt.completeopt = "menuone,noselect,fuzzy,nosort"
vim.opt.shortmess:append("c")
vim.opt.mouse = "a"
vim.g.editorconfig = true

vim.opt.wildmenu = true
vim.opt.wildmode = "longest:full,full"
vim.opt.wildoptions = "pum,tagfile"

