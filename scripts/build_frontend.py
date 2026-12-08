Import("env")
import os
import subprocess

print("\n=== [PRE-BUILD] Memulai Build Frontend Svelte ===")

project_dir = env.get("PROJECT_DIR")
web_dir = os.path.join(project_dir, "web")

# 1. Build Svelte (Vite)
print("[1/2] Menjalankan 'pnpm run build' di folder web...")
result = subprocess.run(["pnpm", "run", "build"], cwd=web_dir)
if result.returncode != 0:
    print("[ERROR] Gagal build Svelte.")
    env.Exit(1)

# 2. Generate Header C++
print("[2/2] Menjalankan 'svelteesp32'...")
source_path = os.path.join(web_dir, "dist")
output_path = os.path.join(project_dir, "src", "svelteesp32.h")

# Gunakan executable lokal dari node_modules/.bin
# Di Linux/macOS, path-nya adalah 'node_modules/.bin/svelteesp32'
# Di Windows, path-nya adalah 'node_modules\\.bin\\svelteesp32.cmd'
svelteesp32_bin = os.path.join(web_dir, "node_modules", ".bin", "svelteesp32")

# Fallback jika file .bin tidak ada (misal di Windows)
if not os.path.exists(svelteesp32_bin):
    svelteesp32_bin = os.path.join(web_dir, "node_modules", ".bin", "svelteesp32.cmd")

# Coba ganti '-e psychic' menjadi '-e espidf' atau '-e async'
cmd = [
    svelteesp32_bin,
    "-e", "psychic",      # <-- Kembali ke psychic
    "-s", source_path,
    "-o", output_path,
    "--etag=always",
    "--gzip=always"        # <-- Matikan gzip untuk menghindari CONTENT_LENGTH_MISMATCH
]

# Jalankan dari dalam folder web agar path relatif bekerja
result = subprocess.run(cmd, cwd=web_dir)
if result.returncode != 0:
    print("[ERROR] Gagal generate svelteesp32.h.")
    env.Exit(1)

print("=== [PRE-BUILD] Selesai. Header siap. ===\n")
