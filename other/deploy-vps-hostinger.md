# Host `webc` on a Hostinger VPS Subdomain with aaPanel

Beginner step-by-step guide to go from a fresh Hostinger VPS to a live HTTPS
subdomain managed with aaPanel.

---

## Step 1: Check Your Hostinger VPS & Find Your IP

1. Log in to **Hostinger hPanel** -> **VPS** -> click **Manage** next to your server.
2. Copy your **VPS IPv4 address** (shown on the Overview page).
3. Check **OS & Panel -> Operating System**:
   - Must be **64-bit Linux x86_64** (recommended: **Ubuntu 22.04 LTS** or
     **Ubuntu 24.04 LTS**; Hostinger KVM VPS plans are 64-bit x86_64).
   - `webc` uses x86_64 assembly in `third_party/coroutine/coroutine.c`, so ARM
     servers will not work.
   - Start with a **clean OS** (no Nginx, Apache, or MySQL pre-installed) before
     installing aaPanel. If you already installed other panels, use **Change
     OS** -> Plain **Ubuntu 22.04 / 24.04** (warning: this erases existing VPS data).

---

## Step 2: Create Your Subdomain in Hostinger DNS

1. In Hostinger hPanel, go to **Domains** -> click **Manage** on your domain -> **DNS / Nameservers**.
2. Under **Manage DNS records**, add an **A record**:
   - **Type**: `A`
   - **Name**: your chosen subdomain prefix (for example, type `pos` to create `pos.yourdomain.com`)
   - **Points to**: paste your **VPS IPv4 address**
   - **TTL**: leave default (e.g. `300` or `14400`)
3. Click **Add Record**.
   *(DNS usually takes 1–15 minutes to update. You can verify later in a
   terminal with `ping pos.yourdomain.com`—it should show your VPS IP.)*

> **Note:** If your lecturer gave you a subdomain under *their* domain instead
> of your own, ask them to add that `A` record pointing to your VPS IPv4 address.

---

## Step 3: Connect to Your VPS (SSH)

1. In Hostinger hPanel -> **VPS** -> click **Browser terminal** (button at the
   top right), **or** open a terminal on your computer and run:
   ```bash
   ssh root@YOUR_VPS_IP
   ```
2. Enter your root password when asked (characters won't show as you type; press Enter).

---

## Step 4: Install aaPanel

Run these commands one by one in the SSH terminal:

```bash
apt update && apt upgrade -y
```

Download and run the official free aaPanel installer:

```bash
URL=https://www.aapanel.com/script/install_panel_en.sh && if [ -f /usr/bin/curl ];then curl -ksSO $URL ;else wget --no-check-certificate -O install_panel_en.sh $URL;fi;bash install_panel_en.sh
```

- When asked `Do you want to install aaPanel to the /www directory now?(y/n):`, type **`y`** and press **Enter**.
- Wait 2–5 minutes for installation to finish.
- **Copy and save the summary printed at the end**:
  - **Internet Address** (looks like `https://YOUR_VPS_IP:PORT/secret_path`)
  - **username**
  - **password**

> If you forget these later, run `bt default` in SSH to print them again.

---

## Step 5: Open Required Ports in Hostinger Firewall

Hostinger has a cloud firewall outside your VPS. If the aaPanel port is blocked, the browser page will spin and time out.

1. In Hostinger hPanel -> **VPS** -> **Manage** -> **Security -> Firewall**.
2. Create a firewall group (or edit the active one) and allow **TCP** inbound from `Anywhere` (`0.0.0.0/0`) for:
   - **`22`** (SSH)
   - **`80`** (HTTP — needed for Let's Encrypt SSL)
   - **`443`** (HTTPS)
   - **Your aaPanel port** (the port number shown in `Internet Address`, e.g. `7800`, `8888`, or the random port from install)
3. Click **Activate** on your VPS.

*(Do **not** open port `8080` publicly. `webc` will listen only on `127.0.0.1:8080`, and Nginx will forward traffic safely to it.)*

---

## Step 6: Log In to aaPanel and Install Nginx

1. Open the **aaPanel Internet Address** in your browser.
   - If your browser warns about a self-signed certificate on the IP address, click **Advanced -> Proceed** (this is normal before binding a domain).
2. Enter the `username` and `password` from Step 4.
3. A popup asks which software stack to install:
   - Choose **Nginx** only (you do **not** need Apache or PHP for `webc`).
   - Select **Fast** compilation and click **One-click**.
   - *(If you missed the popup, go to **App Store** on the left sidebar -> search **Nginx** -> click **Install**.)*
4. While Nginx installs, go to **Security -> Firewall** on the aaPanel left sidebar and verify ports `22`, `80`, `443`, and your aaPanel port are allowed.

---

## Step 7: Install `webc` Build & Runtime Tools (in SSH)

Back in your SSH terminal (or aaPanel's **Terminal** tab on the left sidebar), install compiler and helper tools:

```bash
apt install -y build-essential pkg-config git curl
```

Optional tools used by `webc` features (recommended):

```bash
# OpenSSL dev headers (needed if you want OpenSSL hashing instead of built-in SHA-256)
apt install -y libssl-dev

# Image uploads (/users, /pos/products pictures convert to WebP via ffmpeg)
apt install -y ffmpeg

# PDF/DOCX reports (/reports requires LibreOffice + Khmer fonts)
apt install -y libreoffice fonts-khmeros fonts-noto-core

# Only if using MariaDB instead of SQLite:
# apt install -y libmariadb-dev
```

Install Tailwind CSS v4 standalone CLI (`nob.c` runs `tailwindcss-linux-x64` during build):

```bash
curl -fsSL -o /tmp/tailwindcss https://github.com/tailwindlabs/tailwindcss/releases/latest/download/tailwindcss-linux-x64
install -m 0755 /tmp/tailwindcss /usr/local/bin/tailwindcss-linux-x64
rm /tmp/tailwindcss
```

---

## Step 8: Upload and Build `webc`

Put the project files under `/www/wwwroot/webc_c` (you can use `git clone`, `scp`, or aaPanel's **Files** menu -> Upload & Extract):

```bash
cd /www/wwwroot
git clone YOUR_REPO_URL webc_c
cd /www/wwwroot/webc_c
```

Ensure `./resource/image/company_icon.png` exists (required by `nob.c`'s asset bundler), create the upload and database folders, and build:

```bash
mkdir -p build/bin resource/image/upload /var/lib/webc
cc -x c -I. -o build/bin/nob nob.c
./build/bin/nob
```

Test that it runs:

```bash
./build/bin/webc version
```

Give the web user (`www`, created by aaPanel) ownership of the project and DB folder:

```bash
chown -R www:www /www/wwwroot/webc_c /var/lib/webc
```

---

## Step 9: Run `webc` Permanently in the Background

You need `webc` to stay running even after you close SSH. Use `systemd` (built into Ubuntu):

Create `/etc/systemd/system/webc.service`:

```bash
cat <<'EOF' > /etc/systemd/system/webc.service
[Unit]
Description=WebC Server
After=network.target

[Service]
Type=simple
User=www
Group=www
WorkingDirectory=/www/wwwroot/webc_c
Environment="WEBC_DB=/var/lib/webc/db"
ExecStart=/www/wwwroot/webc_c/build/bin/webc serve 8080
Restart=always
RestartSec=3

[Install]
WantedBy=multi-user.target
EOF
```

> **Why `WorkingDirectory=/www/wwwroot/webc_c`?** `webc` opens `migrations/` and `./resource/` using relative paths, so it must start from the project root.

Start and verify:

```bash
systemctl daemon-reload
systemctl enable --now webc
systemctl status webc
curl -I http://127.0.0.1:8080/
```

You should see `HTTP/1.1 200 OK` (the storefront at `/`).

---

## Step 10: Connect Your Subdomain & SSL in aaPanel

Now tell aaPanel's Nginx to receive HTTPS traffic on `pos.yourdomain.com` and forward it to `http://127.0.0.1:8080`.

1. In aaPanel left sidebar, click **Website** -> **Proxy Project** (if using an older aaPanel layout without Proxy Project, see the note below).
2. Click **Add proxy** -> **Default project**:
   - **Domain name**: `pos.yourdomain.com`
   - **Target**: choose **URL address** and enter `http://127.0.0.1:8080`
   - **Send Host**: leave default (`$host` or `$http_host`)
3. Click **Confirm** / **Submit**.
4. Turn on HTTPS:
   - Click **Not set** (or **SSL**) in the SSL column on your new proxy row.
   - Choose **Let's Encrypt**, check your subdomain `pos.yourdomain.com`, enter your email, and click **Apply**.
   - Toggle **Force HTTPS** ON (top right of the SSL popup).
5. Increase upload size limit to match `webc` (`MAX_REQUEST_BODY` = 8 MiB in `src/http/serve.c`):
   - Click **Modify** -> **Config** (or **Proxy file**) on your site, and make sure `client_max_body_size` is at least `8M;` inside the `server { ... }` block, then save.

*(Alternative if your aaPanel only has **Website -> PHP Project / HTML**): Click **Add site** -> enter `pos.yourdomain.com` -> PHP version **Static** -> submit. First click **SSL -> Let's Encrypt** and apply SSL. **After** SSL succeeds, open site settings -> **Reverse Proxy -> Add Reverse Proxy** -> Target URL `http://127.0.0.1:8080`. Applying SSL first avoids Let's Encrypt verification hitting the proxy.)*

---

## Step 11: Verify and Secure

1. Open `https://pos.yourdomain.com/` in your browser — you should see the storefront with a valid padlock icon.
2. Go to `https://pos.yourdomain.com/login` and sign in with the seeded demo admin account (`sd.staff1` / `posadmin1`).
3. **Important:** Immediately change the password or create your own admin user and deactivate the seeded demo accounts (`sd.staff1`, `sd.staff2`, `sd.staff3`) so no one can log in with the default password.

---

## Useful Commands Later

- **Check if `webc` is running:** `systemctl status webc`
- **View live logs:** `journalctl -u webc -f`
- **Rebuild & restart after editing code:**
  ```bash
  cd /www/wwwroot/webc_c
  sudo -u www git pull
  sudo -u www ./build/bin/nob
  systemctl restart webc
  ```
