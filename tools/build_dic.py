#!/usr/bin/env python3
"""
MC68000 / Human68k 軽量かな漢字変換エンジン用 辞書コンパイラ (Production v1.2)

v1.1 からの修正 (静的レビュー指摘の全件対応):
- ヘッダ struct.pack の書式不足 (">4sHHHHIIII36s", 64バイト) を修正
- 2階層バケット分割時に1文字単語 (助詞「は」等) が単独バケットに取り残され
  検索から漏れる問題を、1文字単語レコードの各2文字バケットへの複製で修正
- エンジン上限 (MAX_BUCKETS / WORK_BUF_SIZE) 超過時の警告と必要値表示、
  最大バケット上位一覧、--strict-limits でのエラー化
- 品詞クラスタリングを階層的粗視化に変更 (文字列ソート順の比例合流を廃止)。
  助動詞は活用型全体 (特殊・ダ/タ/ナイ/タイ/マス等) で区別、名詞の接尾・非自立・
  固有名詞・代名詞は細分類まで区別。連接コスト平均は辞書出現頻度で重み付け
- CP932 の NEC/IBM 拡張文字 (X68000 フォントに無い字) を含むエントリを除外
- 表記上限を63バイトに (エンジン側バッファ64バイト = NUL込みのため)
- --conn / --id-def の指定ミスをエラー化、連接ファイル行数・id.def 整合性検証
- 除外・重複等の統計表示、辞書ファイル/エントリの重複排除
- 連接ファイルのストリーミング読み込み (全行保持を廃止)、出力の原子的置換

### 実行コマンド例（Mozc 辞書一式を指定する場合）
```bash
python3 build_dic.py \
  --dict mozc/src/data/dictionary_oss/dictionary0*.txt \
  --conn mozc/src/data/dictionary_oss/connection_single_column.txt \
  --id-def mozc/src/data/dictionary_oss/id.def \
  --out m68k_sys.dic \
  --pos-count 128 \
  --max-cost 8500
```
"""

import argparse
import glob
import math
import os
import struct
import sys
from collections import Counter, defaultdict

# ---------------------------------------------------------
# バイナリフォーマット定数
# ---------------------------------------------------------
MAGIC = b"M68D"
VERSION = 4  # v4: 連接表int8量子化 (v3: スキップ索引+コスト順、索引なしは v1)
HEADER_SIZE = 64

# 2階層バケット分割のしきい値 (バイト)
BUCKET_SPLIT_THRESHOLD = 1536

# Cエンジン側と合わせる文頭・文末(BOS/EOS)品詞ID
POS_BOS_EOS = 0

# Cエンジン側 (dic_test.c) の既定上限。超過すると kkc_open_dict が失敗する
ENGINE_MAX_BUCKETS = 4096
ENGINE_WORK_BUF_SIZE = 4096
SKIP_INDEX_THRESHOLD = 4096  # これを超えるバケットにスキップ索引を付ける (0=無効)
SKIP_INDEX_CHUNK = 1024      # スキップ索引のチャンク目標サイズ  # 読込チャンク。最大バケット長とは独立 (ストリーミング走査)

# エンジン側の制約に合わせた読み・表記の上限 (バイト)
MAX_YOMI_BYTES = 64
MAX_SURFACE_BYTES = 63  # 表記バッファ64バイト (NUL終端込み) のため


def warn(msg: str) -> None:
    print(f"[WARN] {msg}", file=sys.stderr)


# ---------------------------------------------------------
# Shift_JIS 変換 (X68000 で表示できる範囲に限定)
# ---------------------------------------------------------
def to_sjis_x68k(text: str) -> tuple[bytes | None, str | None]:
    """
    CP932 に変換し、X68000 フォント (JIS X 0208 ベース) に無い
    NEC/IBM 拡張文字を含む場合は除外する。
    戻り値: (バイト列, None) 成功 / (None, 除外理由 'sjis'|'x68k_ext')
    """
    try:
        data = text.encode("cp932")
    except UnicodeEncodeError:
        return None, "sjis"

    i = 0
    while i < len(data):
        b1 = data[i]
        if (0x81 <= b1 <= 0x9F) or (0xE0 <= b1 <= 0xFC):
            # 0x87: NEC特殊文字, 0xEB以降: ユーザー定義/NEC選定IBM漢字/IBM拡張漢字
            if b1 == 0x87 or b1 > 0xEA:
                return None, "x68k_ext"
            i += 2
        elif b1 in (0x80, 0xA0) or b1 >= 0xFD:
            return None, "x68k_ext"
        else:
            i += 1
    return data, None


def extract_sjis_char(data: bytes, pos: int) -> tuple[int, int]:
    """
    SJISバイト列の pos 位置から1文字取り出し、(16bit値, 消費バイト数) を返す。
    1バイト文字(半角カナ等)は上位バイト0x00の16bit値として統一扱う。
    """
    if pos >= len(data):
        return (0, 0)
    b1 = data[pos]
    if (0x81 <= b1 <= 0x9F) or (0xE0 <= b1 <= 0xFC):
        if pos + 1 < len(data):
            b2 = data[pos + 1]
            return ((b1 << 8) | b2, 2)
    return (b1, 1)


def make_bucket_key(yomi_sjis: bytes, chars: int) -> int:
    """
    バケット検索用の32ビットキーを生成する。
    chars=1: (ch1 << 16) | 0x0000
    chars=2: (ch1 << 16) | ch2
    """
    ch1, step1 = extract_sjis_char(yomi_sjis, 0)
    if chars == 1 or step1 == 0:
        return ch1 << 16
    ch2, _ = extract_sjis_char(yomi_sjis, step1)
    return (ch1 << 16) | ch2


def bucket_key_to_str(key32: int) -> str:
    """バケットキーを表示用文字列にする (デコード不能時は16進表記)。"""
    raw = b""
    for ch in (key32 >> 16, key32 & 0xFFFF):
        if ch == 0:
            continue
        raw += ch.to_bytes(2, "big") if ch > 0xFF else bytes([ch])
    try:
        return raw.decode("cp932")
    except UnicodeDecodeError:
        return f"0x{key32:08X}"


# ---------------------------------------------------------
# 品詞クラスタリング (id.def ベース、階層的粗視化)
# ---------------------------------------------------------
def pos_signature(pos_desc: str, level: int) -> str:
    """
    Mozc id.def の品詞文字列から接続特性のシグネチャを作る。
    level 0 が最も細かく、枠に収まらない場合は level を上げて
    文法的に意味のある単位で粗視化する (無関係な品詞同士の合流を避ける)。
    """
    fields = (pos_desc.split(",") + ["*"] * 7)[:7]
    major, sub1, sub2, _sub3, ctype, cform = fields[:6]
    ctype_group = ctype.split("・")[0]  # 五段・カ行 -> 五段, 特殊・ダ -> 特殊

    if level >= 4:
        return major

    if major == "助動詞":
        # 特殊・ダ/タ/ナイ/タイ/マス等は前接品詞の要求が全く違うため
        # 活用型全体で区別する (先頭2文字では潰れてしまう)
        if level == 0:
            return f"{major}:{ctype}:{cform}"
        if level <= 2:
            return f"{major}:{ctype}"
        return major

    if major in ("動詞", "形容詞"):
        if level == 0:
            return f"{major}:{sub1}:{ctype_group}:{cform}"
        if level == 1:
            return f"{major}:{sub1}:{cform}"
        if level == 2:
            return f"{major}:{cform}"
        return f"{major}:{sub1}"

    if major == "名詞":
        if level == 0 and sub1 in ("接尾", "非自立", "固有名詞", "代名詞"):
            # 接尾 (人名/地域/助数詞/サ変接続…) 等は細分類で接続が変わる
            return f"{major}:{sub1}:{sub2}"
        return f"{major}:{sub1}"

    if major == "助詞":
        if level == 0:
            return f"{major}:{sub1}:{sub2}"
        return f"{major}:{sub1}"

    # 副詞・接頭詞・記号・その他・感動詞・接続詞・連体詞・フィラー等
    if level == 0 and sub2 != "*":
        return f"{major}:{sub1}:{sub2}"
    return f"{major}:{sub1}"


def parse_id_def(id_def_path: str) -> dict[int, str]:
    raw_defs: dict[int, str] = {}
    dup = 0
    with open(id_def_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(None, 1)
            if len(parts) != 2:
                continue
            try:
                pid = int(parts[0])
            except ValueError:
                continue
            if pid < 0:
                warn(f"id.def: 負の品詞ID {pid} を無視します")
                continue
            if pid in raw_defs:
                dup += 1
            raw_defs[pid] = parts[1]
    if dup:
        warn(f"id.def: 品詞IDの重複定義が {dup} 件ありました (後勝ち)")
    return raw_defs


def pos_signature_mixed(pos_desc: str) -> str:
    """品詞枠の配分を変えた混合プロファイル (約183クラスタ)。
    動詞は活用型グループ×活用形、助動詞は活用型、形容詞は活用形、
    その他は最細粒度で区別する。"""
    fields = (pos_desc.split(",") + ["*"] * 7)[:7]
    major, ctype, cform = fields[0], fields[4], fields[5]
    if major == "動詞":
        return f"動詞:{ctype.split('・')[0]}:{cform}"
    if major == "助動詞":
        return pos_signature(pos_desc, 1)
    if major == "形容詞":
        return pos_signature(pos_desc, 2)
    return pos_signature(pos_desc, 0)


def build_pos_mapping_from_id_def(
    id_def_path: str, orig_pos_count: int, target_pos_count: int,
    profile: str = "uniform"
) -> tuple[list[int], dict[str, int]]:
    """
    Mozc の id.def を読み込み、1 〜 (target_pos_count - 1) の縮退品詞IDへ
    マッピングする (ID 0 は BOS/EOS 用に予約)。
    シグネチャが枠を超える場合は階層的粗視化の level を上げて収める。
    戻り値は (マッピング, シグネチャ -> クラスタID)。比例配分で
    合流した場合はシグネチャ対応が一意でないため空辞書を返す。
    """
    raw_defs = parse_id_def(id_def_path)

    over = [pid for pid in raw_defs if pid >= orig_pos_count]
    if over:
        raise ValueError(
            f"id.def の品詞ID {max(over)} が連接表サイズ {orig_pos_count} を超えています。"
            " id.def と connection_single_column.txt の版が合っているか確認してください。"
        )
    missing = [pid for pid in range(1, orig_pos_count) if pid not in raw_defs]
    if missing:
        warn(f"id.def に定義が無い品詞IDが {len(missing)} 件あります (その他として扱います)")

    usable_slots = target_pos_count - 1
    mapping = [1] * orig_pos_count
    mapping[POS_BOS_EOS] = POS_BOS_EOS

    chosen_level = None
    sig_groups: dict[str, list[int]] = {}
    if profile == "mixed":
        sig_groups = defaultdict(list)
        for pid in range(1, orig_pos_count):
            desc = raw_defs.get(pid, "その他,*")
            sig_groups[pos_signature_mixed(desc)].append(pid)
        if len(sig_groups) <= usable_slots:
            chosen_level = -1
    else:
        for level in range(5):
            sig_groups = defaultdict(list)
            for pid in range(1, orig_pos_count):
                desc = raw_defs.get(pid, "その他,*")
                sig_groups[pos_signature(desc, level)].append(pid)
            if len(sig_groups) <= usable_slots:
                chosen_level = level
                break

    print(
        f"   id.def 解析: 元品詞数={orig_pos_count}, "
        f"クラスタ数={len(sig_groups)} (粗視化level={chosen_level}) -> {usable_slots} 枠"
    )

    sorted_sigs = sorted(sig_groups.keys())
    sig_to_cluster: dict[str, int] = {}
    if chosen_level is None:
        # level 4 (大分類のみ) でも収まらない場合の最終手段。
        # target 128/256 では通常起きない。
        warn("大分類だけでも枠に収まらないため、比例配分で合流させます")
        for idx, sig in enumerate(sorted_sigs):
            assigned_id = 1 + (idx * usable_slots) // len(sorted_sigs)
            for pid in sig_groups[sig]:
                mapping[pid] = assigned_id
    else:
        for idx, sig in enumerate(sorted_sigs):
            sig_to_cluster[sig] = idx + 1
            for pid in sig_groups[sig]:
                mapping[pid] = idx + 1

    return mapping, sig_to_cluster


def build_pos_mapping_fallback(orig_pos_count: int, target_pos_count: int) -> list[int]:
    """id.def 未指定時のフォールバック均等マッピング (ID 0 は BOS/EOS 用に予約)"""
    if orig_pos_count < 2:
        raise ValueError(f"元品詞数が不正です: {orig_pos_count}")
    mapping = [1] * orig_pos_count
    mapping[POS_BOS_EOS] = POS_BOS_EOS
    usable_slots = target_pos_count - 1
    for i in range(1, orig_pos_count):
        mapping[i] = 1 + ((i - 1) * usable_slots) // max(1, orig_pos_count - 1)
    return mapping


# ---------------------------------------------------------
# 連接コスト表の読み込みと圧縮
# ---------------------------------------------------------
def peek_connection_size(conn_path: str) -> int:
    """connection_single_column.txt の先頭行 (元品詞数) だけを読む。"""
    with open(conn_path, "r", encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                size = int(line)
                if size < 2:
                    raise ValueError(f"連接表サイズが不正です: {size}")
                return size
    raise ValueError(f"連接コストファイルが空です: {conn_path}")


def compress_matrix(
    conn_path: str,
    pos_map: list[int],
    target_pos_count: int,
    lid_counts: Counter,
    rid_counts: Counter,
    total_entries: int,
    agg: str = "weighted",
    tau: float = 1000.0,
    quantize: int = 0,
    row_adjustments: dict[int, int] | None = None,
) -> bytes:
    """
    Mozcの connection_single_column.txt をストリーミングで読み込み、
    縮退・量子化した連接コスト表 (ビッグエンディアン int16) を返す。

    ファイルの並びは外側が左ノードの rid、内側が右ノードの lid で、
    エンジン側の matrix[prev_rid * pos_count + next_lid] と一致させる。
    クラスタ内平均は辞書での出現頻度 (rid出現数 × lid出現数) で重み付けし、
    実際には現れない品詞IDの極端なコストに引きずられないようにする。
    """
    orig_pos_count = len(pos_map)
    rid_weight = [rid_counts.get(i, 0) for i in range(orig_pos_count)]
    lid_weight = [lid_counts.get(i, 0) for i in range(orig_pos_count)]
    rid_weight[POS_BOS_EOS] = max(rid_weight[POS_BOS_EOS], total_entries)
    lid_weight[POS_BOS_EOS] = max(lid_weight[POS_BOS_EOS], total_entries)

    sum_wc = [[0] * target_pos_count for _ in range(target_pos_count)]
    sum_w = [[0] * target_pos_count for _ in range(target_pos_count)]
    sum_c = [[0] * target_pos_count for _ in range(target_pos_count)]
    cnt_c = [[0] * target_pos_count for _ in range(target_pos_count)]
    min_c = [[None] * target_pos_count for _ in range(target_pos_count)]
    sum_exp = [[0.0] * target_pos_count for _ in range(target_pos_count)]

    expected = orig_pos_count * orig_pos_count
    seen = 0
    with open(conn_path, "r", encoding="utf-8") as f:
        for line in f:
            if line.strip():
                break
        r = 0
        l = 0
        mr = pos_map[0]
        wr = rid_weight[0]
        for line in f:
            line = line.strip()
            if not line:
                continue
            if seen >= expected:
                raise ValueError(
                    f"連接コストの件数が多すぎます (期待 {expected} 件)。"
                    " ファイルの版が合っているか確認してください。"
                )
            cost = int(line)
            ml = pos_map[l]
            w = wr * lid_weight[l]
            if w:
                sum_wc[mr][ml] += w * cost
                sum_w[mr][ml] += w
            sum_c[mr][ml] += cost
            cnt_c[mr][ml] += 1
            if min_c[mr][ml] is None or cost < min_c[mr][ml]:
                min_c[mr][ml] = cost
            if agg in ("softmin", "blend"):
                sum_exp[mr][ml] += math.exp(-cost / tau)
            seen += 1
            l += 1
            if l == orig_pos_count:
                l = 0
                r += 1
                if r < orig_pos_count:
                    mr = pos_map[r]
                    wr = rid_weight[r]

    if seen != expected:
        raise ValueError(
            f"連接コストの件数が不足しています (期待 {expected} 件, 実際 {seen} 件)。"
            " ファイルが途中で切れていないか確認してください。"
        )

    flat_matrix = []
    for r in range(target_pos_count):
        for l in range(target_pos_count):
            if agg == "blend" and cnt_c[r][l] > 0 and sum_w[r][l] > 0:
                soft = -tau * math.log(sum_exp[r][l] / cnt_c[r][l])
                weighted = sum_wc[r][l] / sum_w[r][l]
                val = round(0.5 * soft + 0.5 * weighted)
            elif agg == "softmin" and cnt_c[r][l] > 0:
                val = round(-tau * math.log(sum_exp[r][l] / cnt_c[r][l]))
            elif agg == "min" and min_c[r][l] is not None:
                val = min_c[r][l]
            elif agg == "weighted" and sum_w[r][l] > 0:
                val = round(sum_wc[r][l] / sum_w[r][l])
            elif cnt_c[r][l] > 0:
                val = round(sum_c[r][l] / cnt_c[r][l])
            else:
                val = 0
            # クラスタ後接コストの補正 (例: 係助詞クラスタの行を
            # -500。クラスタ集約で膨らんだ係助詞->次文節の連接が
            # は->葉 のような逆転を起こすため。EOS 列は対象外)
            if row_adjustments and l != POS_BOS_EOS and r in row_adjustments:
                val += row_adjustments[r]
            flat_matrix.append(max(-32768, min(32767, val)))

    if quantize:
        # v4: int8 量子化 (エンジン側で quantize 倍に戻す)。RAM 半減用
        return bytes(
            max(-128, min(127, round(v / quantize))) & 0xFF
            for v in flat_matrix
        )
    return struct.pack(f">{len(flat_matrix)}h", *flat_matrix)


# ---------------------------------------------------------
# Mozc 辞書TSVのパース
# ---------------------------------------------------------
def parse_mozc_dictionaries(
    dic_patterns: list[str], max_cost: int, katakana_penalty: int = 0,
    word_cost_scale: float = 1.0, length_bonus: int = 0,
    hiragana_penalty: int = 0
) -> tuple[list[tuple], Counter, Counter, Counter]:
    """
    Mozc辞書TSV群を読み込み、元の品詞IDのままの
    (yomi_sjis, surface_sjis, lid_orig, rid_orig, cost) リストと統計を返す。
    """
    files: list[str] = []
    seen_files: set[str] = set()
    for pat in dic_patterns:
        matched = sorted(glob.glob(pat))
        if not matched:
            warn(f"辞書パターンに一致するファイルがありません: {pat}")
        for fp in matched:
            real = os.path.realpath(fp)
            if real in seen_files:
                warn(f"辞書ファイルの重複指定を無視します: {fp}")
                continue
            seen_files.add(real)
            files.append(fp)

    if not files:
        raise FileNotFoundError(f"辞書ファイルが見つかりません: {dic_patterns}")

    entries: list[tuple] = []
    seen_entries: set[tuple] = set()
    stats: Counter = Counter()
    lid_counts: Counter = Counter()
    rid_counts: Counter = Counter()

    for fp in files:
        print(f"Loading {fp} ...")
        with open(fp, "r", encoding="utf-8") as f:
            for line in f:
                line = line.rstrip("\r\n")
                if not line or line.startswith("#"):
                    continue
                stats["total_lines"] += 1
                parts = line.split("\t")
                if len(parts) < 5:
                    stats["malformed"] += 1
                    continue

                yomi_str, lid_s, rid_s, cost_s, surf_str = parts[:5]
                try:
                    lid_orig = int(lid_s)
                    rid_orig = int(rid_s)
                    cost = int(cost_s)
                except ValueError:
                    stats["malformed"] += 1
                    continue
                if lid_orig < 0 or rid_orig < 0 or not yomi_str or not surf_str:
                    stats["malformed"] += 1
                    continue
                if cost > max_cost:
                    stats["over_max_cost"] += 1
                    continue

                yomi_sjis, reason = to_sjis_x68k(yomi_str)
                if yomi_sjis is None:
                    stats[f"yomi_{reason}"] += 1
                    continue
                surf_sjis, reason = to_sjis_x68k(surf_str)
                if surf_sjis is None:
                    stats[f"surface_{reason}"] += 1
                    continue
                if len(yomi_sjis) > MAX_YOMI_BYTES or len(surf_sjis) > MAX_SURFACE_BYTES:
                    stats["too_long"] += 1
                    continue

                if katakana_penalty and surf_str and yomi_str and \
                        all("\u30a1" <= ch <= "\u30f6" or ch == "\u30fc" for ch in surf_str) and \
                        all("\u3041" <= ch <= "\u3096" or ch == "\u30fc" for ch in yomi_str):
                    # Mozc では「デス」「ヲ」等のカタカナ表記がコスト0で並ぶため、
                    # ひらがな読みに対するカタカナ表記にペナルティを課す
                    cost += katakana_penalty
                if hiragana_penalty and surf_str == yomi_str and len(yomi_sjis) >= 4:
                    # 「ほん」「みず」等、漢字表記がある語のかな表記を抑える
                    cost += hiragana_penalty
                cost = round(cost * word_cost_scale) - length_bonus * len(yomi_sjis)
                cost = max(0, min(32767, cost))
                entry = (yomi_sjis, surf_sjis, lid_orig, rid_orig, cost)
                if entry in seen_entries:
                    stats["duplicate"] += 1
                    continue
                seen_entries.add(entry)
                entries.append(entry)
                lid_counts[lid_orig] += 1
                rid_counts[rid_orig] += 1

    return entries, stats, lid_counts, rid_counts


def pack_word_record(yomi_sjis: bytes, surface_sjis: bytes, lid: int, rid: int, cost: int) -> bytes:
    """
    偶数アドレスアライメントを保証した1単語レコードをパックする。
    [yomi_len(1B)][surf_len(1B)][lid(1B)][rid(1B)][cost(2B)][yomi][surface][pad(0..1B)]
    """
    cost_clamped = max(-32768, min(32767, cost))
    header = struct.pack(">BBBBh", len(yomi_sjis), len(surface_sjis), lid, rid, cost_clamped)
    raw = header + yomi_sjis + surface_sjis
    if len(raw) % 2 != 0:
        raw += b"\x00"
    return raw


# ---------------------------------------------------------
# 2階層バケット分割
# ---------------------------------------------------------
def build_two_level_buckets(
    entries: list[tuple], split_threshold: int
) -> tuple[list[tuple[int, bytes, int]], Counter]:
    """
    2階層バケット分割を実行し、(bucket_key, bucket_data, entry_count) の
    キー昇順リストと統計を返す。

    分割時に1文字単語 (助詞「は」等) が単独の1文字バケットに取り残されると、
    2文字バケットが存在する入力ではエンジンがそちらだけを読んで候補から漏れる。
    そのため1文字単語レコードを、同じ先頭文字の全2文字バケットへ複製する
    (1文字バケット自体も、入力末尾・フォールバック用に残す)。
    """
    level1_groups: dict[int, list[tuple]] = defaultdict(list)
    for ent in entries:
        level1_groups[make_bucket_key(ent[0], chars=1)].append(ent)

    final_buckets: dict[int, tuple[bytes, int]] = {}
    stats: Counter = Counter()

    for key1, group_entries in level1_groups.items():
        group_entries.sort(key=lambda x: (x[0], x[4]))
        packed_records = [pack_word_record(*e) for e in group_entries]
        total_bytes = sum(len(r) for r in packed_records)

        if total_bytes > split_threshold:
            stats["split_groups"] += 1
            level2_groups: dict[int, list[tuple]] = defaultdict(list)
            for ent in group_entries:
                level2_groups[make_bucket_key(ent[0], chars=2)].append(ent)

            one_char_entries = [
                e for e in group_entries if make_bucket_key(e[0], chars=2) == key1
            ]
            for key2, sub_entries in level2_groups.items():
                if key2 != key1 and one_char_entries:
                    sub_entries = one_char_entries + sub_entries
                    stats["duplicated_1char_records"] += len(one_char_entries)
                sub_entries.sort(key=lambda x: (x[0], x[4]))
                sub_blob = b"".join(pack_word_record(*e) for e in sub_entries)
                final_buckets[key2] = (sub_blob, len(sub_entries))
        else:
            final_buckets[key1] = (b"".join(packed_records), len(group_entries))

    stats["level1_groups"] = len(level1_groups)
    buckets = sorted(
        ((key, blob, count) for key, (blob, count) in final_buckets.items()),
        key=lambda x: x[0],
    )
    return buckets, stats


# ---------------------------------------------------------
# main
# ---------------------------------------------------------

def add_skip_index(blob: bytes, threshold: int, chunk_size: int):
    """大きいバケットにスキップ索引を付ける (フォーマット v2)。

    レイアウト:
      [skip_count u16][head_len u16]
      [索引エントリ x skip_count: chunk_offset u32, 先頭読み8バイト]
      [先頭セクション: 読み5バイト以下の短い単語]
      [チャンク列: 残りの単語 (読み6バイト以上)]
    短い単語は先頭セクションへ抽出して並べ替える (各セクション内は
    読み順を保つ)。索引が不要なバケットは (blob, False) を返す。
    """
    if threshold <= 0 or len(blob) <= threshold:
        return blob, False

    records = []  # (blob bytes, yomi)
    pos = 0
    while pos + 6 <= len(blob):
        ylen, slen = blob[pos], blob[pos + 1]
        rec_size = (6 + ylen + slen + 1) & ~1
        records.append((blob[pos:pos + rec_size], blob[pos + 6:pos + 6 + ylen]))
        pos += rec_size
    assert pos == len(blob), "バケット内レコード境界が合わない"

    # 短い単語は読み順では先頭に集まらない (1文字バケットで「とああ」<「とわ」)
    # ため、先頭セクションへ抽出して並べ替える。各セクション内は読み順を保つ。
    head_recs = [r for r in records if len(r[1]) <= 5]
    rest_recs = [r for r in records if len(r[1]) > 5]
    # チャンク列は読み先頭6バイトのグループ内をコスト昇順にする (v3)。
    # エンジンは候補上限到達で走査を止められるため、安い候補から拾うほど
    # 読み込み量が減る。グループ間は読み順を保つので索引キーはそのまま使える。
    rest_recs.sort(key=lambda r: (r[1][:6], struct.unpack(">h", r[0][4:6])[0], r[1]))
    head_blob = b"".join(r[0] for r in head_recs)
    rest_blob = b"".join(r[0] for r in rest_recs)
    head_len = len(head_blob)

    # チャンク境界: chunk_size バイト以上たまったら次のレコードで切る
    chunk_starts = []  # (rest 内 offset, 先頭読み)
    cur_start = None
    off = 0
    for rec, yomi in rest_recs:
        if cur_start is None:
            cur_start = off
            chunk_starts.append((off, yomi))
        elif off - cur_start >= chunk_size:
            cur_start = off
            chunk_starts.append((off, yomi))
        off += len(rec)

    header_size = 4 + 12 * len(chunk_starts)
    assert head_len <= 0xFFFF and len(chunk_starts) <= 0xFFFF
    out = [struct.pack(">HH", len(chunk_starts), head_len)]
    for off, yomi in chunk_starts:
        key8 = yomi[:8].ljust(8, b"\x00")
        out.append(struct.pack(">I", header_size + head_len + off) + key8)
    out.append(head_blob)
    out.append(rest_blob)
    return b"".join(out), True


def main() -> int:
    parser = argparse.ArgumentParser(description="MC68000 / Human68k 軽量変換エンジン用 辞書コンパイラ (v1.2)")
    parser.add_argument("--dict", nargs="+", required=True, help="Mozc辞書テキスト (例: dictionary0*.txt)")
    parser.add_argument("--conn", default="", help="Mozc連接コストファイル (connection_single_column.txt)")
    parser.add_argument("--id-def", default="", help="Mozc品詞定義ファイル (id.def) ※指定すると文法クラスタリングを実行")
    parser.add_argument("--out", default="m68k_sys.dic", help="出力バイナリ辞書パス")
    parser.add_argument("--pos-profile", choices=["uniform", "mixed"], default="uniform",
                        help="品詞クラスタリングの配分 (mixed は動詞を細かく、約183クラスタ)")
    parser.add_argument("--pos-count", type=int, default=160,
                        help="縮退後の品詞数 (16-256。160で粗視化level1が収まる)")
    parser.add_argument("--max-cost", type=int, default=6000,
                        help="収録する単語生起コストの上限 (実測: 8500では106万語/27MB/バケット上限超過、6000で22.7万語/5.5MB)")
    parser.add_argument("--split-threshold", type=int, default=BUCKET_SPLIT_THRESHOLD, help="2文字バケット分割しきい値(バイト)")
    parser.add_argument("--engine-max-buckets", type=int, default=ENGINE_MAX_BUCKETS,
                        help="エンジン側 MAX_BUCKETS (超過時に警告)")
    parser.add_argument("--engine-work-buf", type=int, default=ENGINE_WORK_BUF_SIZE,
                        help="エンジン側 WORK_BUF_SIZE (読込チャンク。最大バケット長超過は情報表示のみ)")
    parser.add_argument("--matrix-agg", choices=["weighted", "mean", "min", "softmin", "blend"], default="softmin",
                        help="連接表クラスタ集約方式")
    parser.add_argument("--conn-quantize", type=int, default=64,
                        help="連接表の量子化ステップ (0=無効、64でint8化=v4)")
    parser.add_argument("--matrix-tau", type=float, default=1000.0,
                        help="softmin 集約の温度")
    parser.add_argument("--kakari-particle-bonus", type=int, default=500,
                        help="係助詞クラスタ後接コストの割引 (集約で膨らんだ"
                             "係助詞->次文節連接による は->葉 型逆転の補正。"
                             "実測で500が適量、0で無効)")
    parser.add_argument("--word-cost-scale", type=float, default=0.7,
                        help="単語コストの倍率")
    parser.add_argument("--length-bonus", type=int, default=0,
                        help="読み1バイトあたりのコスト割引 (長い単語を優遇)")
    parser.add_argument("--hiragana-penalty", type=int, default=500,
                        help="表記=読み (2かな以上) へのペナルティ")
    parser.add_argument("--katakana-penalty", type=int, default=800,
                        help="ひらがな読みのカタカナ表記へのコスト加算")
    parser.add_argument("--skip-threshold", type=int, default=SKIP_INDEX_THRESHOLD,
                        help="このバイト数を超えるバケットにスキップ索引を付ける (0=無効)")
    parser.add_argument("--skip-chunk", type=int, default=SKIP_INDEX_CHUNK,
                        help="スキップ索引のチャンク目標サイズ(バイト)")
    parser.add_argument("--strict-limits", action="store_true",
                        help="エンジン上限を超えたらエラーで終了する (出力しない)")
    args = parser.parse_args()

    if not (16 <= args.pos_count <= 256):
        parser.error("--pos-count は16-256で指定してください")
    if args.split_threshold <= 0:
        parser.error("--split-threshold は正の値を指定してください")
    if args.max_cost < 0:
        parser.error("--max-cost は0以上を指定してください")
    if args.kakari_particle_bonus < 0:
        parser.error("--kakari-particle-bonus は0以上を指定してください")
    if args.skip_threshold < 0 or args.skip_chunk < 256:
        parser.error("--skip-threshold は0以上、--skip-chunk は256以上を指定してください")
    if args.engine_max_buckets <= 0 or args.engine_work_buf <= 0:
        parser.error("--engine-max-buckets / --engine-work-buf は正の値を指定してください")

    if args.conn and not os.path.isfile(args.conn):
        parser.error(f"--conn のファイルが存在しません: {args.conn}")
    if args.id_def and not os.path.isfile(args.id_def):
        parser.error(f"--id-def のファイルが存在しません: {args.id_def}")

    try:
        if args.conn:
            orig_pos_count = peek_connection_size(args.conn)
        elif args.id_def:
            orig_pos_count = max(parse_id_def(args.id_def).keys(), default=1) + 1
        else:
            orig_pos_count = None

        print("1. Mozc単語辞書の読み込み・SJIS変換...")
        entries, stats, lid_counts, rid_counts = parse_mozc_dictionaries(
            args.dict, args.max_cost, args.katakana_penalty,
            args.word_cost_scale, args.length_bonus, args.hiragana_penalty)
        if not entries:
            raise ValueError("有効な単語が1件もありません。--dict と --max-cost を確認してください。")
        print(f"   有効単語数: {len(entries):,} 語 (全 {stats['total_lines']:,} 行)")
        for key, label in [
            ("over_max_cost", "コスト上限超過"),
            ("yomi_sjis", "読みがSJIS変換不能"),
            ("surface_sjis", "表記がSJIS変換不能"),
            ("yomi_x68k_ext", "読みにX68000表示不能文字"),
            ("surface_x68k_ext", "表記にX68000表示不能文字"),
            ("too_long", f"長さ超過 (読み>{MAX_YOMI_BYTES}B/表記>{MAX_SURFACE_BYTES}B)"),
            ("malformed", "形式不正"),
            ("duplicate", "重複エントリ"),
        ]:
            if stats[key]:
                print(f"   除外[{label}]: {stats[key]:,} 件")

        if orig_pos_count is None:
            orig_pos_count = max(max(lid_counts), max(rid_counts)) + 1
            orig_pos_count = max(orig_pos_count, 2)

        print(f"2. 連接コスト表の構築 (元品詞数={orig_pos_count} -> POS={args.pos_count})...")
        sig_to_cluster: dict[str, int] = {}
        if args.id_def:
            pos_map, sig_to_cluster = build_pos_mapping_from_id_def(
                args.id_def, orig_pos_count, args.pos_count,
                args.pos_profile)
        else:
            print("   [INFO] id.def 未指定のため、ID番号ベースの均等縮退を使用します。")
            pos_map = build_pos_mapping_fallback(orig_pos_count, args.pos_count)

        # 係助詞クラスタの後接補正。クラスタ特定はシグネチャ名で
        # 行い ID 決め打ちにしない (mixed では細分化された複数
        # クラスタが該当し得る)。
        row_adjustments: dict[int, int] = {}
        if args.kakari_particle_bonus:
            for sig, cid in sig_to_cluster.items():
                if sig == "助詞:係助詞" or sig.startswith("助詞:係助詞:"):
                    row_adjustments[cid] = -args.kakari_particle_bonus
            if row_adjustments:
                print(f"   係助詞後接補正: クラスタ {sorted(row_adjustments)} "
                      f"を {-args.kakari_particle_bonus} (EOS列除く)")
            else:
                warn("係助詞クラスタを特定できないため後接補正を適用しません"
                     " (id.def 未指定、または粗視化で合流しています)")

        if args.conn:
            matrix_blob = compress_matrix(
                args.conn, pos_map, args.pos_count, lid_counts, rid_counts,
                len(entries), args.matrix_agg, args.matrix_tau,
                args.conn_quantize, row_adjustments
            )
        else:
            warn("連接コストファイル未指定のため、ダミー(0埋め)行列を生成します。変換は単語コストのみで決まります。")
            if args.conn_quantize:
                matrix_blob = bytes(args.pos_count ** 2)
            else:
                matrix_blob = struct.pack(
                    f">{args.pos_count * args.pos_count}h", *([0] * (args.pos_count ** 2))
                )

        mapped_entries = []
        out_of_range = 0
        for yomi, surf, lid_orig, rid_orig, cost in entries:
            if lid_orig < len(pos_map):
                lid = pos_map[lid_orig]
            else:
                lid = 1
                out_of_range += 1
            if rid_orig < len(pos_map):
                rid = pos_map[rid_orig]
            else:
                rid = 1
                out_of_range += 1
            mapped_entries.append((yomi, surf, lid, rid, cost))
        if out_of_range:
            warn(
                f"品詞IDが範囲外の単語が {out_of_range} 件ありました (ID 1 に寄せています)。"
                " 辞書と連接表/id.def の版が合っているか確認してください。"
            )

        print("3. 2階層バケット分割・偶数アライメントパッキング...")
        buckets, bucket_stats = build_two_level_buckets(mapped_entries, args.split_threshold)
        indexed_buckets = 0
        index_overhead = 0
        new_buckets = []
        for key32, blob, count in buckets:
            blob2, indexed = add_skip_index(blob, args.skip_threshold, args.skip_chunk)
            if indexed:
                indexed_buckets += 1
                index_overhead += len(blob2) - len(blob)
            new_buckets.append((key32, blob2, count))
        buckets = new_buckets
        max_bucket_size = max((len(b[1]) for b in buckets), default=0)
        print(
            f"   1文字グループ {bucket_stats['level1_groups']} 種中 "
            f"{bucket_stats['split_groups']} 種を2文字バケットへ細分化"
            f" (1文字単語の複製 {bucket_stats['duplicated_1char_records']} レコード)"
        )
        print(f"   総バケット数: {len(buckets):,} 個 / 最大バケット長: {max_bucket_size:,} bytes")
        if indexed_buckets:
            print(
                f"   スキップ索引: {indexed_buckets} バケットに付与"
                f" (しきい値 {args.skip_threshold:,} bytes / チャンク {args.skip_chunk:,} bytes /"
                f" 索引オーバーヘッド {index_overhead:,} bytes)"
            )
        for key32, blob, count in sorted(buckets, key=lambda b: len(b[1]), reverse=True)[:5]:
            print(f"   大バケット: 「{bucket_key_to_str(key32)}」 {len(blob):,} bytes / {count:,} 語")

        if len(buckets) > 0xFFFF:
            raise ValueError(f"バケット数が多すぎます: {len(buckets)} (上限 65535)")

        over_buckets = len(buckets) > args.engine_max_buckets
        over_work_buf = max_bucket_size > args.engine_work_buf
        if over_buckets:
            warn(
                f"バケット数 {len(buckets):,} がエンジン上限 MAX_BUCKETS={args.engine_max_buckets:,} を超えています。"
                f" エンジン側を MAX_BUCKETS>={len(buckets):,} にするか、--max-cost を下げてください。"
            )
        if over_work_buf:
            # ストリーミング走査のためオープン失敗にはならないが、
            # 大バケットは変換時のディスク読み込み量に直結するので知らせる
            chunks = (max_bucket_size + args.engine_work_buf - 1) // args.engine_work_buf
            print(
                f"   [INFO] 最大バケット長 {max_bucket_size:,} bytes は作業バッファ "
                f"{args.engine_work_buf:,} bytes の {chunks} チャンク分です"
                " (ストリーミング走査のため動作はしますが、変換時の読み込み量が増えます)"
            )
        if over_buckets and args.strict_limits:
            raise ValueError("エンジン上限を超過したため出力を中止しました (--strict-limits)")

        matrix_offset = HEADER_SIZE
        bucket_index_offset = matrix_offset + len(matrix_blob)
        word_data_offset = bucket_index_offset + len(buckets) * 12

        index_blobs = []
        data_blobs = []
        cur_offset = word_data_offset
        for key32, blob, _count in buckets:
            blen = len(blob)
            assert cur_offset % 2 == 0, "偶数アライメント違反"
            assert blen % 2 == 0, "バケット長奇数違反"
            index_blobs.append(struct.pack(">III", key32, cur_offset, blen))
            data_blobs.append(blob)
            cur_offset += blen

        header_blob = struct.pack(
            ">4sHHHHIIII36s",
            MAGIC,
            VERSION if args.conn_quantize else (3 if indexed_buckets else 1),
            args.pos_count,
            len(buckets),
            args.skip_threshold if indexed_buckets else 0,
            matrix_offset,
            bucket_index_offset,
            word_data_offset,
            max_bucket_size,
            b"\x00" * 36,
        )
        assert len(header_blob) == HEADER_SIZE, "ヘッダサイズ違反"

        tmp_path = args.out + ".tmp"
        with open(tmp_path, "wb") as out_f:
            out_f.write(header_blob)
            out_f.write(matrix_blob)
            out_f.write(b"".join(index_blobs))
            out_f.write(b"".join(data_blobs))
        os.replace(tmp_path, args.out)

    except (ValueError, FileNotFoundError) as e:
        print(f"[ERROR] {e}", file=sys.stderr)
        return 1

    total_kb = os.path.getsize(args.out) / 1024
    print(f"4. 完了: {args.out} ({total_kb:.1f} KB)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
