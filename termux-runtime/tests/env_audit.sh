#!/bin/bash
# Termux Runtime — environment capability audit (spec section 19, step 2)
echo "=== SYSTEM ==="
uname -a
nproc
cat /etc/os-release 2>/dev/null | head -2
free -h | awk '/Mem:/{print "Mem total: "$2}'
df -h /home/z/my-project | tail -1 | awk '{print "Disk avail: "$4}'
echo "=== IDENTITY ==="
id
sudo -n true >/dev/null 2>&1 && echo "sudo: YES (passwordless)" || echo "sudo: NO"
echo "=== TOOLS ==="
for t in git curl wget gcc g++ clang make cmake pkg-config python3 go tar xz unzip jq file readelf patchelf unshare nsenter bwrap proot qemu-x86_64 docker podman skopeo crane time strace ltrace; do
  command -v "$t" >/dev/null 2>&1 && echo "$t: $(command -v "$t")" || echo "$t: MISSING"
done
echo "=== NAMESPACES / KERNEL FEATURES ==="
echo "unprivileged_userns_clone: $(cat /proc/sys/kernel/unprivileged_userns_clone 2>/dev/null || echo 'n/a')"
echo "user.max_user_namespaces: $(cat /proc/sys/user/max_user_namespaces 2>/dev/null || echo 'n/a')"
unshare --user --map-root-user --mount echo "userns+mount(unpriv): OK" 2>&1 | head -1
unshare --mount echo "mountns(as-is): OK" 2>&1 | head -1
echo "=== PTRACE ==="
echo "yama.ptrace_scope: $(cat /proc/sys/kernel/yama/ptrace_scope 2>/dev/null || echo 'no yama')"
grep Seccomp /proc/self/status 2>/dev/null || echo "Seccomp: unknown"
command -v strace >/dev/null 2>&1 && { strace -f -o /dev/null /bin/true >/dev/null 2>&1 && echo "ptrace self-test (strace): OK" || echo "ptrace self-test (strace): DENIED"; } || echo "ptrace self-test: strace unavailable (will test via proot build later)"
echo "=== NETWORK ==="
timeout 10 curl -sI https://github.com -o /dev/null -w "github.com: %{http_code}\n" 2>&1
timeout 10 curl -sI https://raw.githubusercontent.com -o /dev/null -w "raw.githubusercontent.com: %{http_code}\n" 2>&1
timeout 10 curl -sI https://packages.termux.org/apt/termux-main/dists/stable/Release -o /dev/null -w "packages.termux.org: %{http_code}\n" 2>&1
timeout 10 curl -sI https://registry-1.docker.io/v2/ -o /dev/null -w "registry-1.docker.io: %{http_code}\n" 2>&1
timeout 10 curl -sI https://ghcr.io/v2/ -o /dev/null -w "ghcr.io: %{http_code}\n" 2>&1
timeout 10 curl -sI https://archive.ubuntu.com -o /dev/null -w "archive.ubuntu.com: %{http_code}\n" 2>&1
echo "=== C COMPILER QUICK TEST ==="
command -v gcc >/dev/null 2>&1 && { echo 'int main(){return 0;}' > /tmp/t.c && gcc -o /tmp/t /tmp/t.c && /tmp/t && echo "gcc compile+run: OK"; } || echo "gcc: n/a"
echo "=== DONE ==="
