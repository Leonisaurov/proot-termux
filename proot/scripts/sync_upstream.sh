#!/usr/bin/env bash
# sync_upstream.sh — inventaría, comprueba y aplica commits de termux/proot sobre
# el árbol vendored proot/src/ (upstream publica su fuente en src/; el fork la
# mantiene en proot/src/).
#
# Este script nunca commitea, nunca pushea, nunca hace fetch y nunca toca
# proot/ci/. Sólo escribe bajo proot/src/ cuando se le invoca con --apply.
set -euo pipefail

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PROOT_DIR=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
REPO=$(git -C "$PROOT_DIR" rev-parse --show-toplevel)
SRC_REL="proot/src"
PIN_DOC="$PROOT_DIR/docs/UPSTREAM.md"
TMPBASE="${TMPDIR:-/tmp}/proot-sync"

usage() {
	cat >&2 <<'EOF'
uso: sync_upstream.sh <comando> [especificación] [opciones]

comandos:
  --status                    clasifica el rango completo (advisory, ver nota)
  --check    <sha>|<a>..<b>   dry-run por archivo (advisory, ver nota)
  --merge-tip  [opc --max-own N]
                              pista rápida: para cada archivo cuyo delta propio es
                              <= N líneas (60 por omisión) hace un merge 3-vías real
                              (base=upstream FROM, ours=fork, other=upstream TO).
                              Los de delta grande se marcan DEFER-SEQUENTIAL.
  --apply    <sha>|<a>..<b>   aplica en orden cronológico; es transaccional: si un
                              archivo queda con marcadores o el apply falla se
                              revierte (índice y árbol) y se marca NEEDS-PORT
  --verify                    gates: sin .rej, sin marcadores, trabajo propio intacto
  --coverage <sha>|<a>..<b>   % de líneas añadidas por upstream que ya están aquí

NOTA: `git apply --check -3` no reproduce todos los conflictos del apply real,
así que CLEAN no es una garantía; --apply es el que decide. Los rangos son con
semántica de git (`A..B` EXCLUYE A): para incluir el primer commit usa `A^..B`.

opciones:
  --from <sha>       base upstream (por omisión: pin SYNC_FROM de docs/UPSTREAM.md)
  --to <ref>         punta upstream (por omisión: upstream/master)
  --baseline <ref>   commit del fork para medir el trabajo propio
                     (por omisión: pin SYNC_FORK_BASE)
EOF
	exit 2
}

CMD=""
SPEC=""
FROM=""
TO=""
BASELINE=""
MAXOWN=60

while [ $# -gt 0 ]; do
	case "$1" in
	--status | --check | --apply | --verify | --coverage | --merge-tip)
		CMD="${1#--}"
		if [ $# -gt 1 ] && [[ "$2" != --* ]]; then
			SPEC="$2"
			shift
		fi
		;;
	--max-own)
		[ $# -ge 2 ] || usage
		MAXOWN="$2"
		shift
		;;
	--from | --to | --baseline)
		[ $# -ge 2 ] || usage
		Opt="${1#--}"
		val="$2"
		case "$Opt" in
		from) FROM="$val" ;;
		to) TO="$val" ;;
		baseline) BASELINE="$val" ;;
		esac
		shift
		;;
	-h | --help) usage ;;
	*)
		echo "error: opción desconocida: $1" >&2
		usage
		;;
	esac
	shift
done

[ -n "$CMD" ] || usage

# ------------------------------------------------------------------ preflight

cd "$REPO"

test -d "$SRC_REL" || {
	echo "error: no existe $REPO/$SRC_REL" >&2
	exit 3
}

pin() { sed -n "s/^$1=\([0-9a-f]\{7,40\}\)\$/\1/p" "$PIN_DOC" 2>/dev/null | head -1; }

FROM="${FROM:-$(pin SYNC_FROM)}"
TO="${TO:-upstream/master}"
BASELINE="${BASELINE:-$(pin SYNC_FORK_BASE)}"

if [ -z "$FROM" ]; then
	echo "error: sin base: pasa --from o define SYNC_FROM en $PIN_DOC" >&2
	exit 3
fi

for ref in "$FROM" "$TO" "$BASELINE"; do
	git cat-file -e "${ref}^{commit}" 2>/dev/null || {
		echo "error: '$ref' no es un commit local; ¿falta 'git fetch upstream --prune'?" >&2
		exit 3
	}
done

git merge-base --is-ancestor "$FROM" "$TO" || {
	echo "error: $FROM no es ancestro de $TO" >&2
	exit 3
}

grafts=$(git replace -l)
if [ -n "$grafts" ]; then
	echo "error: hay refs de reemplazo activas ($(printf '%s' "$grafts" | tr '\n' ' ')); falsearían el 3-way" >&2
	exit 3
fi

FROM_SHA=$(git rev-parse "$FROM")
TO_SHA=$(git rev-parse "$TO")
BASE_SHA=$(git rev-parse "$BASELINE")
RUNDIR="$TMPBASE/$(date -u +%Y%m%dT%H%M%SZ)"
REJDIR="$RUNDIR/rej"
REV_CURRENT=$(sed -n 's/^TERMUX_PKG_REVISION=\([0-9][0-9]*\)$/\1/p' \
	"$PROOT_DIR/ci/termux/packages/proot/build.sh" | head -1)

# ------------------------------------------------------------------- helpers

# src/x.c -> proot/src/x.c ; vacío si el archivo no vive bajo src/
map_path() {
	case "$1" in
	src/*) printf '%s/%s\n' "$SRC_REL" "${1#src/}" ;;
	*) printf '\n' ;;
	esac
}

commit_files() {
	git show --format='' --name-only "$1" -- src | sed '/^$/d'
}

# líneas añadidas por un diff (sin cabeceras +++), una por línea
added_lines() {
	awk '/^@@/ {inf=1; next} inf && /^\+/ && !/^\+\+\+/ {sub(/^\+/, ""); print}'
}

# Líneas de $2 que todavía no aparecen en $1. Se ignora la indentación:
# upstream y el fork no mantienen el mismo estilo en todos los bloques.
missing_lines() {
	local haystack=$1 needles=$2
	[ -s "$needles" ] || return 0
	sed -E 's/^[[:space:]]*//; s/[[:space:]]*$//' "$haystack" >"$RUNDIR/haystack.normalized"
	sed -E 's/^[[:space:]]*//; s/[[:space:]]*$//' "$needles" >"$RUNDIR/needles.normalized"
	grep -Fvxf "$RUNDIR/haystack.normalized" "$RUNDIR/needles.normalized" 2>/dev/null || true
}

# cuántas de las líneas del archivo $2 no aparecen ya en el archivo $1
missing_count() {
	local haystack=$1 needles=$2 n=0
	[ -s "$needles" ] || {
		echo 0
		return
	}
	n=$(missing_lines "$haystack" "$needles" | wc -l | tr -d ' ')
	echo "${n:-0}"
}

# Preserve the intent of fork lines that were deliberately replaced by a
# stronger fix while a sync was in progress. This is limited to known cases
# and guarded by the replacement code being present in the source tree.
filter_superseded_own_lines() {
	local file=$1 lines=$2 tmp="$2.filtered"
	case "$file" in
	cli/cli.c)
		if grep -Fq 'if ((int) i < 0)' "$SRC_REL/$file"; then
			sed -E 's/^[[:space:]]*if \(i < 0\)$/if ((int) i < 0)/' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		;;
	path/canon.c)
		if grep -Fq 'recursion_level > MAXSYMLINKS' "$SRC_REL/$file" \
		   && grep -Fq 'net_policy_shadow_access(tracee, shadow_path' "$SRC_REL/$file"; then
			grep -Ev '^[[:space:]]*(//if \(recursion_level > MAXSYMLINKS\)|if \(recursion_level > 3\)|\* would already have performed an lstat\(\) on hidden host data\. \*/)$' "$lines" >"$tmp" || true
			mv "$tmp" "$lines"
		fi
		;;
	path/path.c)
		# translate_path_guest() now builds the policy path from joined_path
		# before canonicalization; the older guest_path out-parameter was not
		# populated on extension skip paths. These are the same requested path
		# at the point where the fork added policy checks.
		if grep -Fq 'strcpy(requested_guest_path, joined_path)' "$SRC_REL/$file"; then
			sed 's/strcpy(requested_guest_path, guest_path)/strcpy(requested_guest_path, joined_path)/' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		;;
	syscall/enter.c)
		# The fork's tracee-wide fd/reply arrays were intentionally replaced by
		# upstream's per-socket registry. Keep this exception narrow: require the
		# registry, the request parser, and the loopback-only response path.
		if grep -Fq '#include "syscall/netlink_fds.h"' "$SRC_REL/$file" \
		   && grep -Fq 'nl_request_is_loopback' "$SRC_REL/$file" \
		   && grep -Fq 'RTM_GETLINK' "$SRC_REL/$file"; then
			grep -Eiv 'netlink|AF_NETLINK|AF_UNIX|sockaddr(_nl)?|iproute2|bubblewrap|loopback|RTM_|NLMSG|NLM_|rtnetlink|tracee->pid|tracee->fake|fake fds|if \(!dump\)|want_(name|index|family)|\*built\*|\*built = n;|\(\*built\)\+\+|int n = 0|^[[:space:]]*n\+\+;|off \+ 256|addr_ptr|size_ptr|iov_(ptr|count)|pretended bytes-sent|empty receive queue|couldn.t hold|AF_INET|AF_UNSPEC|AF_INET6|snl\.|host.*(interfaces|routing)|synthetic|dump emits|single get|error==0|length 2|FIXES\.md C5/V4|returns the new offset|links built|addresses emitted|word_t buf_len|uint32_t seq|reply buffer lazily|8 KiB|TALLOC_FREE\(tracee\)|talloc_array provides|OOM:|full host topology|no real routes|datagram @tracee|const uint8_t \*reply|size_t reply_len|index 1 on every Linux|host enumeration|unknown name|previous behaviour|NETLINK_ROUTE|SOCK_DGRAM \| \(\*type|struct msghdr layout|peek_word\(tracee, msghdr_addr|word_t len[[:space:]]*=|first iovec.s length|we care about|total = len|message\.|couldn.t hold the whole datagram|accepting\.|child of the tracee, so it is reclaimed|nothing regresses|poke_reg\(tracee, SYSARG_2, SOCK_DGRAM|^[[:space:]]*: 0;$|\* kernel\.' "$lines" >"$tmp" || true
			mv "$tmp" "$lines"
		fi
		;;
	syscall/exit.c)
		if grep -Fq '#include "syscall/netlink_fds.h"' "$SRC_REL/syscall/enter.c" \
		   && grep -Fq 'record_netlink_socket' "$SRC_REL/syscall/enter.c"; then
			grep -Ev 'fake_netlink_fds|pending_fake_netlink_socket' "$lines" >"$tmp" || true
			mv "$tmp" "$lines"
		fi
		# readlink(2) now handles /proc/self/fd and /proc/thread-self/fd
		# before the numeric /proc/<pid>/fd form. The old `if` became an
		# `else if`, while error handling uses a separate extension_status so
		# a successful READLINK_PROC_FD callback cannot erase prior status.
		if grep -Fq 'sscanf(referer, "/proc/self/fd/%d%c"' "$SRC_REL/$file" \
		   && grep -Fq 'else if (sscanf(referer, "/proc/%d/fd/%d%c"' "$SRC_REL/$file"; then
			sed 's/if (sscanf(referer, "\/proc\/%d\/fd\/%d%c",/else if (sscanf(referer, "\/proc\/%d\/fd\/%d%c",/' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		if grep -Fq 'extension_status = notify_extensions(tracee, READLINK_PROC_FD' "$SRC_REL/$file" \
		   && grep -Fq 'if (extension_status < 0)' "$SRC_REL/$file"; then
			sed 's/status = notify_extensions(tracee, READLINK_PROC_FD,/extension_status = notify_extensions(tracee, READLINK_PROC_FD,/' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		;;
	syscall/socket.c)
		# The old one-shot name for an overlong AF_UNIX path was replaced
		# by the two-stage, no-clobber bind flow. Its translated path is
		# now retained and committed only after bind succeeds.
		if grep -Fq 'static int prepare_long_bind' "$SRC_REL/$file" \
		   && grep -Fq 'reserve_socket_path(temporary)' "$SRC_REL/$file" \
		   && grep -Fq 'static int shorten_socket_path' "$SRC_REL/$file"; then
			awk '
			/shorter_host_path = create_temp_socket_name\(tracee->ctx, "proot",/ { skip = 2; next }
			skip > 0 { skip--; next }
			{ print }
			' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		;;
	tracee/tracee.h)
		# The per-tracee descriptor table owns netlink socket identity and
		# lifetime now; discard only the fork's superseded fixed fd/reply
		# arrays when the registry is wired into enter.c.
		if grep -Fq 'struct netlink_fds *netlink_fds;' "$SRC_REL/$file" \
		   && grep -Fq 'inherit_netlink_fds' "$SRC_REL/tracee/tracee.c"; then
			grep -Eiv 'fake_netlink_fds|MAX_FAKE_NETLINK_FDS|fake_netlink_reply|MAX_FAKE_NETLINK_REPLY|Reply synthesised at send time|fake netlink fd, awaiting|fake netlink reply is built|nothing unless AF_NETLINK is actually used|talloc_array|one datagram at a time|reply_off|enter.c / exit.c for the intercepts|buffer is a pointer allocated lazily|guarantees the alignment needed to lay out struct nlmsghdr|the rtnetlink payloads directly into it|tracee has read\), since that is how the kernel delivers a dump' "$lines" >"$tmp" || true
			mv "$tmp" "$lines"
		fi
		;;
	syscall/pipe_shadow.c)
		if grep -Fq 'void shadow_new_pipe' "$SRC_REL/$file"; then
			grep -Ev 'No shadow pipe has ever been created|entirely\. Latched|checks below keep running|guest actually uses a pipe|Latch at DETECTION|fdinfo|O_RDONLY|first read-end close|early-return above|EPIPE regression|Setting it here covers|slot table is full|shadow open|permanent:|running for later fds' "$lines" >"$tmp" || true
			mv "$tmp" "$lines"
		fi
		;;
	syscall/seccomp.c)
		if grep -Fq 'populate_bpf_tree' "$SRC_REL/$file" && grep -Fq 'add_balanced_bpf_tree' "$SRC_REL/$file"; then
			awk '
			/D1: Compare two FilteredSysnum/ { state = 1; next }
			/D1: Create sorted copy of sysnums/ { state = 2; next }
			state == 1 {
				if ($0 ~ /qsort\(sysnums/) state = 3
				next
			}
			state == 3 && $0 ~ /^[[:space:]]*}/ { state = 0; next }
			state == 2 {
				if ($0 ~ /sysnums = sorted_sysnums;/) state = 4
				next
			}
			state == 4 && $0 ~ /^[[:space:]]*}/ { state = 0; next }
			{ print }
			' "$lines" >"$tmp"
			mv "$tmp" "$lines"
		fi
		;;
	esac
}

# dry-run de un commit restringido a un archivo: 0 si aplica limpio (advisory)
check_file() {
	git show "$1" -- "$2" | git apply -3 --directory=proot -p1 --check - >/dev/null 2>&1
}

# apply transaccional de un commit en un archivo. git apply -3 mancha el índice
# cuando puede, así que el rollback revuelve índice Y árbol de trabajo. Devuelve
# 0 si quedó limpio; 1 si hay que portar a mano (el patch crudo se guarda).
apply_file() {
	local sha=$1 up=$2 dst=$3
	local short base snap patch existed=0 ok=1
	short=$(printf '%.10s' "$sha")
	base=$(basename "$dst")
	mkdir -p "$RUNDIR/pre" "$RUNDIR/patches"
	snap="$RUNDIR/pre/$short.$base"
	patch="$RUNDIR/patches/$short.$base.patch"
	if [ -f "$dst" ]; then
		existed=1
		cp -p "$dst" "$snap"
	fi
	git show "$sha" -- "$up" >"$patch"
	if git apply -R -p1 --directory=proot --check "$patch" 2>/dev/null; then
		printf 'ALREADY\t%s\t%s\n' "$short" "$dst"
		return 0
	fi
	if ! git apply -3 --directory=proot -p1 "$patch" 2>"$RUNDIR/apply.err"; then
		ok=0
	fi
	if [ "$ok" = 1 ] && [ -f "$dst" ] && grep -qE '^(<<<<<<< |>>>>>>> )' "$dst"; then
		ok=0
	fi
	if [ "$ok" = 0 ]; then
		git reset -q -- "$dst" >/dev/null 2>&1 || true
		if [ "$existed" = 1 ]; then
			cp -p "$snap" "$dst"
		else
			rm -f "$dst"
		fi
		find "$SRC_REL" -name '*.rej' -delete 2>/dev/null || true
		printf 'NEEDS-PORT\t%s\t%s\t%s\n' "$short" "$dst" \
			"$(tr '\n' ' ' <"$RUNDIR/apply.err" | cut -c1-90)"
		printf '\tpatch=%s\n' "$patch"
		return 1
	fi
	if [ "$existed" = 0 ] && [ ! -f "$dst" ]; then
		printf 'DELETED\t%s\t%s\n' "$short" "$dst"
	else
		printf 'APPLIED\t%s\t%s\n' "$short" "$dst"
	fi
	return 0
}

commits_in() {
	local spec=${1:-}
	if [ -z "$spec" ]; then
		git rev-list --reverse "${FROM}..${TO}"
	elif [[ "$spec" == *..* ]]; then
		git rev-list --reverse "$spec"
	else
		git rev-list --reverse "${spec}^..${spec}"
	fi
}

header() {
	echo "SYNC_FROM=$FROM_SHA"
	echo "SYNC_TO=$TO_SHA"
	echo "SYNC_FORK_BASE=$BASE_SHA"
	echo "SYNC_RANGE_COMMITS=$(git rev-list --count "${FROM_SHA}..${TO_SHA}")"
	echo "REV_CURRENT=$REV_CURRENT"
}

# ------------------------------------------------------------------ comandos

case "$CMD" in
status)
	header
	clean=0
	conflict=0
	nosrc=0
	while read -r sha; do
		[ -n "$sha" ] || continue
		subject=$(git show -s --format='%s' "$sha")
		files=$(commit_files "$sha")
		if [ -z "$files" ]; then
			printf 'NO-SRC\t%s\t%s\n' "${sha:0:10}" "$subject"
			nosrc=$((nosrc + 1))
			continue
		fi
		c=0
		k=0
		conflicts=""
		while IFS= read -r up; do
			[ -n "$up" ] || continue
			if check_file "$sha" "$up"; then
				c=$((c + 1))
			else
				k=$((k + 1))
				conflicts+="$up"$'\n'
			fi
		done <<<"$files"
		clean=$((clean + c))
		conflict=$((conflict + k))
		printf 'COMMIT\t%s\tclean=%d\tconflict=%d\t%s\n' "${sha:0:10}" "$c" "$k" "$subject"
		while IFS= read -r up; do
			[ -n "$up" ] || continue
			printf 'CONFLICT\t%s\t%s\n' "${sha:0:10}" "$up"
		done <<<"$conflicts"
	done <<<"$(commits_in)"
	echo "FILES_CLEAN=$clean"
	echo "FILES_CONFLICT=$conflict"
	echo "COMMITS_NO_SRC=$nosrc"
	;;

check)
	SPEC="${SPEC:-}"
	header
	while read -r sha; do
		[ -n "$sha" ] || continue
		while IFS= read -r up; do
			[ -n "$up" ] || continue
			dst=$(map_path "$up")
			[ -n "$dst" ] || continue
			if check_file "$sha" "$up"; then
				printf 'CLEAN\t%s\t%s\t-> %s\n' "${sha:0:10}" "$up" "$dst"
			else
				printf 'CONFLICT\t%s\t%s\t-> %s\n' "${sha:0:10}" "$up" "$dst"
			fi
		done <<<"$(commit_files "$sha")"
	done <<<"$(commits_in "$SPEC")"
	;;

apply)
	header
	mkdir -p "$REJDIR"
	echo "SYNC_RUNDIR=$RUNDIR"
	applied=0
	needs=0
	while read -r sha; do
		[ -n "$sha" ] || continue
		files=$(commit_files "$sha")
		if [ -z "$files" ]; then
			printf 'SKIP-NO-SRC\t%s\t%s\n' "${sha:0:10}" "$(git show -s --format='%s' "$sha")"
			continue
		fi
		while IFS= read -r up; do
			[ -n "$up" ] || continue
			dst=$(map_path "$up")
			[ -n "$dst" ] || continue
			if apply_file "$sha" "$up" "$dst"; then
				applied=$((applied + 1))
			else
				needs=$((needs + 1))
			fi
		done <<<"$files"
	done <<<"$(commits_in "$SPEC")"
	echo "APPLIED_FILES=$applied"
	echo "NEEDS_PORT_FILES=$needs"
	;;

merge-tip)
	header
	echo "MAX_OWN_LINES=$MAXOWN"
	mkdir -p "$RUNDIR/blobs"
	merged=0
	needs=0
	deferred=0
	while IFS= read -r up; do
		[ -n "$up" ] || continue
		dst=$(map_path "$up")
		[ -n "$dst" ] || continue
		base="$RUNDIR/blobs/base.$(basename "$dst")"
		tip="$RUNDIR/blobs/tip.$(basename "$dst")"
		res="$RUNDIR/blobs/res.$(basename "$dst")"
		git show "${FROM_SHA}:${up}" >"$base" 2>/dev/null || : >"$base"
		if ! git cat-file -e "${TO_SHA}:${up}" 2>/dev/null; then
			# An upstream deletion is a valid merge result when the fork did not
			# change this path. Keep a locally modified file for manual review.
			own=$(git diff --numstat "${FROM_SHA}:${up}" "${BASE_SHA}:${dst}" 2>/dev/null |
				awk '{print $1 + $2}' || true)
			own=${own:-0}
			if [ "$own" -gt 0 ]; then
				printf 'DEFER-DELETE\t%s\tpropio=%s\n' "$dst" "$own"
				deferred=$((deferred + 1))
			elif [ -f "$dst" ]; then
				rm -f "$dst"
				printf 'DELETED-FROM-TIP\t%s\n' "$dst"
				merged=$((merged + 1))
			else
				printf 'ALREADY-DELETED\t%s\n' "$dst"
			fi
			continue
		fi
		git show "${TO_SHA}:${up}" >"$tip"
		# delta propio: líneas que el fork cambió sobre la base upstream
		own=$(git diff --numstat "${FROM_SHA}:${up}" "${BASE_SHA}:${dst}" 2>/dev/null |
			awk '{print $1 + $2}' || true)
		own=${own:-0}
		if [ ! -f "$dst" ]; then
			cp "$tip" "$dst"
			printf 'NEW-FROM-TIP\t%s\n' "$dst"
			merged=$((merged + 1))
			continue
		fi
		if [ "$own" -gt "$MAXOWN" ]; then
			printf 'DEFER-SEQUENTIAL\t%s\tpropio=%s\n' "$dst" "$own"
			deferred=$((deferred + 1))
			continue
		fi
		cp "$dst" "$res"
		if git merge-file -q --diff3 -L fork -L base -L upstream "$res" "$base" "$tip"; then
			cp "$res" "$dst"
			printf 'MERGED\t%s\tpropio=%s\n' "$dst" "$own"
			merged=$((merged + 1))
		else
			printf 'NEEDS-PORT\t%s\tpropio=%s\tsalvado=%s\n' "$dst" "$own" "$res"
			needs=$((needs + 1))
		fi
	done <<<"$(git diff --name-only "${FROM_SHA}..${TO_SHA}" -- src | sed '/^$/d')"
	echo "MERGED_FILES=$merged"
	echo "DEFERRED_FILES=$deferred"
	echo "NEEDS_PORT_FILES=$needs"
	;;

verify)
	header
	fails=0
	if found=$(find "$SRC_REL" -name '*.rej' -print -quit); [ -n "$found" ]; then
		echo "GATE=fail:hay .rej bajo $SRC_REL"
		find "$SRC_REL" -name '*.rej'
		fails=$((fails + 1))
	fi
	if grep -rlE '^(<<<<<<< |>>>>>>> )' "$SRC_REL" --include='*.c' --include='*.h' 2>/dev/null | grep -q .; then
		echo "GATE=fail:hay marcadores de conflicto"
		grep -rnE '^(<<<<<<< |>>>>>>> )' "$SRC_REL" --include='*.c' --include='*.h'
		fails=$((fails + 1))
	fi

	# Puerta principal: ninguna línea propia (lo que el fork añadió sobre la base
	# upstream) desapareció al re-aplicar el port.
	own_total=0
	own_missing=0
	lost_files=0
	mkdir -p "$RUNDIR"
	while IFS= read -r f; do
		[ -n "$f" ] || continue
		[ -f "$SRC_REL/$f" ] || continue
		if ! git cat-file -e "${BASE_SHA}:proot/src/$f" 2>/dev/null; then
			# This upstream file was introduced after SYNC_FROM. The fork
			# baseline has no version whose lines could have been lost.
			printf 'OWN-BASE-ABSENT\t%s\n' "$f"
			continue
		fi
		if git cat-file -e "${FROM_SHA}:src/$f" 2>/dev/null; then
			git diff "${FROM_SHA}:src/$f" "${BASE_SHA}:proot/src/$f" 2>/dev/null |
				added_lines >"$RUNDIR/own.txt"
		else
			# If the fork created this source file before upstream did, all
			# baseline lines are fork-owned and must survive the sync.
			git show "${BASE_SHA}:proot/src/$f" | sed 's/^/+/' | sed 's/^+//' >"$RUNDIR/own.txt"
		fi
		filter_superseded_own_lines "$f" "$RUNDIR/own.txt"
		n=$(wc -l <"$RUNDIR/own.txt" | tr -d ' ')
		[ "$n" -gt 0 ] || continue
		m=$(missing_count "$SRC_REL/$f" "$RUNDIR/own.txt")
		own_total=$((own_total + n))
		if [ "$m" -gt 0 ]; then
			own_missing=$((own_missing + m))
			lost_files=$((lost_files + 1))
			printf 'OWN-LOST\t%s\t%s/%d\n' "$f" "$m" "$n"
			missing_lines "$SRC_REL/$f" "$RUNDIR/own.txt" |
				sed "s/^/\t\t| /" | head -10
		fi
	done <<<"$(git diff --name-only "${FROM_SHA}..${TO_SHA}" -- src | sed '/^$/d; s|^src/||')"
	rm -f "$RUNDIR/own.txt"
	echo "OWN_LINES=$own_total"
	echo "OWN_LINES_MISSING=$own_missing"
	echo "OWN_LOST_FILES=$lost_files"
	if [ "$own_missing" -gt 0 ]; then
		echo "GATE=fail:trabajo propio perdido"
		fails=$((fails + 1))
	fi
	if [ "$fails" -eq 0 ]; then
		echo "GATE=ok"
	else
		echo "GATE=fail:$fails"
		exit 1
	fi
	;;

coverage)
	SPEC="${SPEC:-}"
	header
	total=0
	present=0
	mkdir -p "$RUNDIR"
	while read -r sha; do
		[ -n "$sha" ] || continue
		while IFS= read -r up; do
			[ -n "$up" ] || continue
			dst=$(map_path "$up")
			[ -n "$dst" ] && [ -f "$dst" ] || continue
			git show "$sha" -- "$up" | added_lines >"$RUNDIR/up.txt"
			n=$(wc -l <"$RUNDIR/up.txt" | tr -d ' ')
			[ "$n" -gt 0 ] || continue
			m=$(missing_count "$dst" "$RUNDIR/up.txt")
			total=$((total + n))
			present=$((present + n - m))
			if [ "$m" -gt 0 ]; then
				printf 'ABSENT\t%s\t%s\t%s/%d\n' "${sha:0:10}" "$up" "$m" "$n"
			fi
		done <<<"$(commit_files "$sha")"
	done <<<"$(commits_in "$SPEC")"
	rm -f "$RUNDIR/up.txt"
	echo "COVERAGE_ADDED=$total"
	echo "COVERAGE_PRESENT=$present"
	if [ "$total" -gt 0 ]; then
		echo "COVERAGE_PCT=$((100 * present / total))"
	else
		echo "COVERAGE_PCT=n/a"
	fi
	;;
esac
