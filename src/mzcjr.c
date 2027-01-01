/*
 * mzcjr.c - Mzcjr conversion core (libmzcjr)
 * MC68000 / Human68k kana-kanji conversion engine, Mozc-style.
 *
 * Derived from the m68k-kkc prototype (dic_test.c) by separating
 * the engine from its test main() and replacing stdio with caller
 * I/O callbacks. Conversion logic, costs and default parameters
 * are unchanged; see LIBRARY_DESIGN.md in the m68k-kkc tree for
 * the staging plan. Dictionary format: M68D v4 (v1-v3 readable).
 */

#include <stdint.h>
#include <string.h>

#include "mzcjr.h"

/* =========================================================
 * 設定定数・メモリプール定義 (静的確保・malloc不使用)
 * ========================================================= */
#define KKC_MAGIC           "M68D"
#define KKC_VERSION         4   /* v4: 連接表int8量子化 (v1-v3も読める) */
#define KKC_CONN_QUANTIZE   64  /* 連接コスト量子化ステップ */
#define KKC_HEADER_SIZE     64

/*
 * エンジン上限 (ビルド時に -D で変更可能。RAM 使用量は ENGINE_LIMITS.md 参照)
 * 既定値は実辞書規模を見据えて MAX_BUCKETS=4096 に拡大。
 * インデックスは RAM 上で 8バイト/バケットに圧縮している (下記 BucketIndex)。
 * バケット本体は作業バッファへチャンク読みして走査するため、
 * WORK_BUF_SIZE は最大バケット長以上である必要はない (下記 build_lattice)。
 * 既定値は実辞書 (pos160) に合わせ 160。連接表は int8 量子化で
 * 160x160=25.6KB。-DKKC_MAX_POS_COUNT で変更可能。
 */
#ifndef KKC_MAX_POS_COUNT
#define KKC_MAX_POS_COUNT   160
#endif
#ifndef KKC_MAX_BUCKETS
#define KKC_MAX_BUCKETS     4096
#endif
#ifndef KKC_WORK_BUF_SIZE
#define KKC_WORK_BUF_SIZE   4096    /* バケット読込チャンク (最大バケット長とは独立) */
#endif
#if KKC_WORK_BUF_SIZE < 256
#error "KKC_WORK_BUF_SIZE must be at least 256 (larger than the maximum word record)"
#endif
#ifndef KKC_READ_CHUNK
#define KKC_READ_CHUNK      1024    /* 読込粒度 (早期打ち切り時の転送削減) */
#endif
#ifndef KKC_CACHE_SIZE
#define KKC_CACHE_SIZE      32768   /* バケットキャッシュ アリーナ (0=無効) */
#endif
#define KKC_CACHE_ENTRIES   64
#ifndef KKC_MAX_CANDIDATES_PER_POS
#define KKC_MAX_CANDIDATES_PER_POS 48 /* 位置ごとの候補上限 (0=無制限、到達で走査停止) */
#endif
#ifndef KKC_CANDIDATE_COST_CEILING
#define KKC_CANDIDATE_COST_CEILING 3000  /* v3: このコスト超の候補で走査停止 (0=無効) */
#endif
#ifndef KKC_RESIZE_MAX_CANDIDATES
#define KKC_RESIZE_MAX_CANDIDATES 128 /* 伸縮再走査で拾う対象範囲候補の上限。
                                       * 先頭/チャンク列とも同一読み内は
                                       * コスト昇順なので安い方から残る。
                                       * 候補リスト上限64の2倍 (表記重複分) */
#endif
#if KKC_READ_CHUNK < 256
#error "KKC_READ_CHUNK must be at least 256"
#endif

/*
 * ワークスペース規模 (ビルド時に -D で変更可能)
 * ノード表記は共有プール化し、ビーム状態はポインタではなくインデックスで
 * 持つことで、ワークスペースは約61KB -> 約27KB になっている。
 */
#ifndef KKC_MAX_INPUT_BYTES
#define KKC_MAX_INPUT_BYTES 128     /* 最大入力読み長 (全角64文字分) */
#endif
#ifndef KKC_MAX_LATTICE_NODES
#define KKC_MAX_LATTICE_NODES 1024  /* ラティス上の最大単語ノード数。
                                     * 512 では自然文20文字前後で枯渇し
                                     * 後半が1文字文節化したため倍増 */
#endif
#ifndef KKC_BEAM_WIDTH
#define KKC_BEAM_WIDTH      10      /* ビームサーチ幅 (各文字位置で保持する上位パス数)。
                                     * 12 から削減: 344文セットで正解文の破壊0件、
                                     * candfast 併用で約15%高速化、ワーク -2,064B */
#endif
#ifndef KKC_SURFACE_POOL_SIZE
#define KKC_SURFACE_POOL_SIZE 4096  /* ノード表記の共有プール (バイト)。
                                     * 実測使用量は最大約2.5KB。8192 から
                                     * 削減してノード倍増分に回した */
#endif
/*
 * 長文時のラティス配分 (2パス方式)。
 * 単パス走査は前半位置でノードを使い切ると後半が未知語
 * フォールバック (1文字) だけになる。入力が
 * KKC_TWO_PASS_MIN_BYTES を超える場合は最初から2パスで構築し、
 * それ以下でも単パスでノード上限に達したら2パスで作り直す
 * (短文・中長文は現行経路のままで、変換結果・読み込み量とも
 * 不変)。2パスでは1巡目に同一スパン上限
 * KKC_PER_SPAN_CAP 件までで全位置を確保し、2巡目で残りを
 * 充填する。構築時は伸縮用に KKC_RESIZE_NODE_RESERVE 個を
 * 残し、満杯でも resize の再走査・合成ノードが作れるようにする。
 */
#ifndef KKC_TWO_PASS_MIN_BYTES
#define KKC_TWO_PASS_MIN_BYTES 72   /* これを超える入力 (36文字超) は直接2パス */
#endif
#ifndef KKC_PER_SPAN_CAP
#define KKC_PER_SPAN_CAP    6       /* 2パス1巡目の同一スパン上限 */
#endif
#ifndef KKC_RESIZE_NODE_RESERVE
#define KKC_RESIZE_NODE_RESERVE 32  /* 構築時に残す伸縮用ノード数 */
#endif
#if KKC_MAX_INPUT_BYTES > 255 || KKC_MAX_LATTICE_NODES > 65534 || \
    KKC_BEAM_WIDTH > 255 || KKC_SURFACE_POOL_SIZE > 65534
#error "workspace parameters exceed index field widths"
#endif
#define KKC_NODE_NONE       0xFFFF  /* ノード/リスト終端センチネル */
#define KKC_SURF_INPUT      0xFFFF  /* 表記が入力文字列そのもの (プール不使用) */

#define POS_BOS_EOS         0       /* 文頭・文末品詞ID */
#define UNKNOWN_WORD_COST   8500    /* 辞書未登録1文字フォールバック時の生起コスト */

/* =========================================================
 * エンディアン読込ヘルパ (MC68000はゼロオーバーヘッド直読み)
 * ========================================================= */
#ifdef __mc68000__
static inline uint16_t read_be16(const void *p) {
    return *(const uint16_t *)p;
}
static inline int16_t read_be16s(const void *p) {
    return *(const int16_t *)p;
}
static inline uint32_t read_be32(const void *p) {
    return *(const uint32_t *)p;
}
#else
static inline uint16_t read_be16(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
}
static inline int16_t read_be16s(const void *p) {
    return (int16_t)read_be16(p);
}
static inline uint32_t read_be32(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
           ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
}
#endif

/* =========================================================
 * バイナリ辞書構造体定義
 * ========================================================= */
typedef struct {
    uint32_t key;       /* 上位16bit: 1文字目SJIS, 下位16bit: 2文字目SJIS or 0 */
    uint32_t offset;    /* ファイル先頭からのオフセット */
    /*
     * ブロック長は保持しない。辞書フォーマット上バケットはキー順に
     * 隙間なく並ぶため、長さは「次バケットの offset - 自 offset」
     * (末尾バケットはファイルサイズ - offset) で求まる。
     * RAM 上のインデックスは 12 -> 8 バイト/バケットになる。
     * 前提が崩れていないことは kkc_open_dict で検証する。
     */
} BucketIndex;

typedef struct {
    uint32_t key;           /* バケットのファイルオフセット */
    uint16_t off;           /* アリーナ内オフセット */
    uint16_t len;           /* 0 = 無効 */
    uint32_t age;           /* LRU 用 */
} KkcCacheEntry;

#ifndef KKC_LEARN_ENTRIES
#define KKC_LEARN_ENTRIES 128  /* 学習エントリ数 (2の冪) */
#endif
#ifndef KKC_LEARN_BONUS
#define KKC_LEARN_BONUS 4000   /* 初回学習時のコストボーナス */
#endif
#ifndef KKC_LEARN_BONUS_STEP
#define KKC_LEARN_BONUS_STEP 1000 /* 再学習ごとの増分 */
#endif
#ifndef KKC_LEARN_BONUS_MAX
#define KKC_LEARN_BONUS_MAX 8000
#endif
/* 1かな助詞 (は・へ・を等) の学習は上限を低く抑える。文脈で
 * 表記が決まる機能語に通常ボーナス (4000-8000) が付くと、
 * 誤変換 (は->葉) が単独文でも勝って固定化し、強制ひらがな化
 * 以外の逃げ道が無くなるため。かな表記そのものの確定も
 * 小さい初期ボーナスで学習対象にし、選び直しで回復できる
 * ようにする。 */
#define KKC_PARTICLE_BONUS 500      /* かな確定の初期ボーナス */
#define KKC_PARTICLE_BONUS_STEP 500 /* かな確定の再学習増分 */
#define KKC_PARTICLE_BONUS_MAX 1000 /* 1かな助詞・非かな表記の上限 */
#define KKC_PARTICLE_KANA_MAX 2000  /* 1かな助詞・かな表記の上限。
                                       非かな表記より高くするのは、
                                       学習済み文脈 (誰ですか等) では
                                       葉経路の優位が1000を超え、
                                       上限1000では選び直しても
                                       第1候補が戻らないため */
#define KKC_LEARN_DECAY 4000  /* 1かな読みで別表記を確定したときの
                                 競合エントリ減衰 (境界学習と同方式) */
#define KKC_LEARN_MAX_LEN 16   /* 読み・表記の最大バイト長 */

typedef struct {
    uint8_t  yomi_len;    /* 0 = 空き */
    uint8_t  surf_len;
    uint16_t bonus;
    uint32_t last_used;   /* LRU 用 */
    char     yomi[KKC_LEARN_MAX_LEN];
    char     surf[KKC_LEARN_MAX_LEN];
} KkcLearnEntry;          /* 40バイト x 128 = 5KB */

/* 文節区切り学習: 切り直して確定した文節の読み+次文節先頭2かなを
 * キーに、そのスパンで切れる経路へボーナスを与える (ボーナス方式。
 * 試作測定で初期4000あれば全例再現し、強制方式に優位性なし)。
 * 表記も保持し、辞書候補が剪定で無い/表記が再走査上限外の
 * スパン (よんで->読んで型) へ直接ノード注入できるようにする。 */
#ifndef KKC_BOUNDARY_ENTRIES
#define KKC_BOUNDARY_ENTRIES 128
#endif
#define KKC_BOUNDARY_MAX_YOMI 24
#define KKC_BOUNDARY_MAX_NEXT 4   /* 次文節先頭2かな */
#define KKC_BOUNDARY_MAX_SURF 24
#define KKC_BOUNDARY_BONUS 4000
#define KKC_BOUNDARY_BONUS_STEP 1000
#define KKC_BOUNDARY_BONUS_MAX 8000
#define KKC_BOUNDARY_DECAY 4000   /* 逆切り直し時の競合境界の減衰 */

typedef struct {
    uint8_t  yomi_len;  /* 0 = 空き */
    uint8_t  next_len;
    uint8_t  surf_len;
    uint8_t  pad;
    uint16_t bonus;
    uint16_t pad2;
    uint32_t last_used; /* LRU 用 */
    char     yomi[KKC_BOUNDARY_MAX_YOMI];
    char     next[KKC_BOUNDARY_MAX_NEXT];
    char     surf[KKC_BOUNDARY_MAX_SURF];
} KkcBoundaryEntry;     /* 64バイト x 128 = 8KB */

/* =========================================================
 * ユーザー辞書 (MUSERDIC.TXT)
 * テキスト形式 1行 "読み<TAB>表記<TAB>品詞ラベル" (Shift_JIS)。
 * 初回使用時に全量を固定表へ読み込み、以後はメモリ上で引く。
 * 文字列は共有プールに詰め、エントリはオフセット+長さのみ保持
 * (8バイト x 512 + プール8KB = 約12KB)。
 * ========================================================= */
#ifndef KKC_USER_ENTRIES
#define KKC_USER_ENTRIES 512   /* ユーザー辞書の最大登録件数 */
#endif
#ifndef KKC_USER_POOL_SIZE
#define KKC_USER_POOL_SIZE 8192 /* 読み+表記の文字列プール */
#endif
#define KKC_USER_MAX_LEN 32    /* 読み・表記の最大バイト長 */
#define KKC_USER_WORD_COST (-4000) /* 注入コスト (初回学習ボーナス相当)。
                                      同読みの辞書候補より確実に優先させる */

/* 品詞ラベル (6分類)。ファイル上は日本語ラベル、内部はこの列挙 */
enum {
    KKC_USER_POS_NOUN = 0,  /* 名詞 (省略時・未知ラベルもこれ) */
    KKC_USER_POS_PROPER,    /* 固有名詞 */
    KKC_USER_POS_VERB,      /* 動詞 */
    KKC_USER_POS_ADJ,       /* 形容詞 */
    KKC_USER_POS_ADV,       /* 副詞 */
    KKC_USER_POS_OTHER,     /* その他 */
    KKC_USER_POS_COUNT
};

/*
 * ラベル -> 代表クラスタID の写像。
 * 根拠: build_dic.py 既定値 (--pos-count 160, uniform) では粗視化
 * level 1 で157クラスタとなり、クラスタIDはシグネチャ文字列の
 * ソート順+1 で決まる。Mozc id.def から算出した代表シグネチャは
 *   名詞:一般=87, 名詞:固有名詞=91, 動詞:自立:基本形=61,
 *   形容詞:自立:基本形=122, 副詞:一般=3, その他:間投=1
 * 既定以外の pos-count / profile で生成した辞書ではIDの意味が
 * ずれるため、その場合はこの表の見直しが必要 (pos_count が
 * ID以下なら名詞クラスタ、さらに小さければ BOS/EOS へ落とす)。
 */
static const uint8_t kkc_user_pos_cluster[KKC_USER_POS_COUNT] = {
    87,   /* 名詞:一般 */
    91,   /* 名詞:固有名詞 */
    61,   /* 動詞:自立:基本形 */
    122,  /* 形容詞:自立:基本形 */
    3,    /* 副詞:一般 */
    1     /* その他:間投 */
};

/* 品詞ラベル文字列 (Shift_JIS) */
static const char *const kkc_user_pos_label[KKC_USER_POS_COUNT] = {
    "\x96\xBC\x8E\x8C",                 /* 名詞 */
    "\x8C\xC5\x97\x4C\x96\xBC\x8E\x8C", /* 固有名詞 */
    "\x93\xAE\x8E\x8C",                 /* 動詞 */
    "\x8C\x60\x97\x65\x8E\x8C",       /* 形容詞 */
    "\x95\x9B\x8E\x8C",                 /* 副詞 */
    "\x82\xBB\x82\xCC\x91\xBC"        /* その他 */
};

typedef struct {
    uint16_t yomi_off;  /* 文字列プール内オフセット */
    uint16_t surf_off;
    uint8_t  yomi_len;  /* 0 = 空き */
    uint8_t  surf_len;
    uint8_t  pos;       /* KKC_USER_POS_* */
    uint8_t  pad;
} KkcUserEntry;         /* 8バイト x 512 = 4KB */

typedef struct {
    int         handle;         /* メイン辞書の保持ハンドル (-1=未オープン) */
    const mzcjr_config *io;     /* ファイルI/Oコールバック */
    uint16_t    pos_count;
    uint16_t    bucket_count;
    uint16_t    version;
    uint16_t    skip_threshold; /* v2: これを超えるバケットにスキップ索引あり (0=なし) */
    uint32_t    stat_read_bytes; /* 変換1回分のバケット読み込み量 (計測用) */
    uint32_t    stat_seeks;
    uint32_t    fp_pos;     /* fp の現在位置 (連続読みでシークを省く) */
    uint32_t    max_bucket_size;
    uint32_t    file_size;      /* 末尾バケット長算出用 */
    uint8_t     learn_filter[32]; /* learn_bonus 事前フィルタ (混合索引) */
    int8_t      conn_matrix[KKC_MAX_POS_COUNT * KKC_MAX_POS_COUNT]; /* int8量子化 */
    BucketIndex buckets[KKC_MAX_BUCKETS];
    uint8_t     work_buf[KKC_WORK_BUF_SIZE] __attribute__((aligned(2)));
#if KKC_CACHE_SIZE > 0
    uint8_t     cache_arena[KKC_CACHE_SIZE];
    KkcCacheEntry cache_entries[KKC_CACHE_ENTRIES];
    uint16_t    cache_used;
    uint32_t    cache_clock;
#endif
    /* 変換学習 (/L)。ファイルは開きっぱなしにせず、load/save 時に
     * その都度オープンして閉じる (ドライブ名変更対策)。
     * パスはコンテキスト側で保持する。 */
    KkcLearnEntry learn[KKC_LEARN_ENTRIES];
    uint32_t    learn_clock;
    uint8_t     learn_dirty;
    KkcBoundaryEntry boundary[KKC_BOUNDARY_ENTRIES];
    uint32_t    boundary_clock;
    /* ユーザー辞書。パスはコンテキスト側で保持する。 */
    KkcUserEntry user[KKC_USER_ENTRIES];
    char        user_pool[KKC_USER_POOL_SIZE];
    uint16_t    user_count;
    uint16_t    user_pool_used;
    uint8_t     user_truncated; /* 上限超過で読み込み打ち切り */
    uint8_t     user_dirty;
} KkcDict;

/* =========================================================
 * ラティス・ビームサーチ用データ構造 (すべて偶数アライメント)
 * ========================================================= */
typedef struct LatticeNode {
    uint8_t  start_pos;     /* 入力文字列上の開始バイト位置 */
    uint8_t  end_pos;       /* 入力文字列上の終了バイト位置 */
    uint8_t  left_id;       /* 左品詞ID */
    uint8_t  right_id;      /* 右品詞ID */
    int16_t  word_cost;     /* 単語生起コスト */
    uint8_t  surf_len;      /* 表記バイト長 */
    uint8_t  pad;           /* 構築パス (0=通常, 1=2パス1巡目, 2=2巡目。
                             * 2巡目の重複排除で1巡目ノードを見分ける) */
    uint16_t surf_off;      /* 表記プール内オフセット (KKC_SURF_INPUT なら入力参照) */
    uint16_t next_idx;      /* 同一開始位置リストの次ノード (KKC_NODE_NONE で終端) */
} LatticeNode;              /* 12バイト (旧76バイト) */

typedef struct BeamState {
    int32_t  total_score;   /* 累積コスト (小さいほど高優先) */
    uint16_t node_idx;      /* 選択した単語ノード (BOS は KKC_NODE_NONE) */
    uint8_t  prev_idx;      /* 前位置ビーム内のインデックス */
    uint8_t  right_id;      /* 末尾品詞ID */
} BeamState;                /* 8バイト (旧14バイト) */

#ifndef KKC_MAX_SEGMENTS
#define KKC_MAX_SEGMENTS 64   /* 変換結果の文節数上限 */
#endif
#ifndef KKC_MAX_CANDIDATES
#define KKC_MAX_CANDIDATES 64 /* 文節ごとの候補数上限 (特殊候補含む) */
#endif

typedef struct {
    uint8_t  start_pos;   /* 読み上の開始バイト位置 */
    uint8_t  end_pos;     /* 読み上の終了バイト位置 */
    uint16_t node_idx;    /* 第1候補として選択されたノード */
    uint8_t  resized;     /* ユーザーが切り直した文節 (確定時に
                             境界学習する。再変換で作り直された
                             文節は立たない) */
    uint8_t  pad;
} KkcSegment;

/* 変換入力に一致した境界学習スパン (位置ごと事前計算) */
#define KKC_BOUNDARY_MATCH_MAX 64
typedef struct {
    uint8_t  start_pos;
    uint8_t  end_pos;
    uint16_t bonus;
    int16_t  entry_idx;
    uint16_t pad;
} KkcBoundaryMatch;

typedef struct {
    LatticeNode  node_pool[KKC_MAX_LATTICE_NODES];
    uint16_t     node_used;
    uint16_t     pos_heads[KKC_MAX_INPUT_BYTES + 1];
    char         surface_pool[KKC_SURFACE_POOL_SIZE];
    uint16_t     surface_used;

    /* 各バイト位置ごとのビーム状態配列 */
    BeamState    beam[KKC_MAX_INPUT_BYTES + 1][KKC_BEAM_WIDTH];
    uint8_t      beam_count[KKC_MAX_INPUT_BYTES + 1];
    uint16_t     pos_candidates;  /* 現在位置で登録した辞書候補数 */
    int16_t      scan_target_end; /* 伸縮用: この終了位置の候補だけ剪定なしで拾う (-1=通常) */
    uint16_t     chunk_candidates; /* チャンク列で登録した候補数 (上限判定用) */
    uint16_t     node_limit;      /* 構築中のノード上限 (伸縮予約を引いた値。
                                   * 構築後は KKC_MAX_LATTICE_NODES に戻す) */
    uint8_t      scan_pass;       /* 構築パス (0=通常, 1/2=2パス各巡目) */
    uint8_t      node_overflow;   /* 構築中にノード上限へ達した */
    uint8_t      span_count[KKC_MAX_INPUT_BYTES + 1];
                                  /* 2パス1巡目: 現在位置の読み長ごとの
                                   * 登録数 (同一スパン上限判定用) */
    uint16_t     pass1_heads[KKC_MAX_INPUT_BYTES + 1];
                                  /* 2パス1巡目終了時の位置ごとの
                                   * ノードリスト先頭 (2巡目の重複排除で
                                   * 1巡目ノードだけを走査するため) */

    /* 直近の変換結果 (次候補取得用)。次の kkc_convert まで有効 */
    char         input_buf[KKC_MAX_INPUT_BYTES + 1];
    KkcSegment   segments[KKC_MAX_SEGMENTS];
    uint8_t      segment_count;

    /* 候補リストのキャッシュ (直近1文節分)。
     * 候補描画では get_segment / get_segment_stat が候補数ぶん
     * 繰り返し呼ばれ、そのたびにリストを再構築すると
     * 候補数 x ノード数 x 重複チェックの多重ループになる
     * (単漢字文節で顕著)。変換・伸縮で世代を進めて無効化する。 */
    uint16_t     cand_cache[KKC_MAX_CANDIDATES];
    uint16_t     cand_cache_gen;
    uint16_t     cand_gen;
    int16_t      cand_cache_seg;
    uint8_t      cand_cache_count;
    uint8_t      cand_cache_start;
    uint8_t      cand_cache_end;
    uint16_t     cand_cache_node;

    /* 境界学習の一致スパン (build_lattice 冒頭で事前計算し、
     * ビームサーチでは位置ごとの小リストだけ引く) */
    KkcBoundaryMatch boundary_match[KKC_BOUNDARY_MATCH_MAX];
    uint8_t      boundary_match_count;
} KkcWorkspace;

/* =========================================================
 * コンテキスト (呼び出し側ワークバッファ内に置く)
 * ライブラリの静的状態はこのポインタのみ。
 * ========================================================= */
#define MZCJR_PATH_MAX 128
typedef struct {
    KkcDict      dict;
    KkcWorkspace ws;
    mzcjr_config cfg;
    char dict_path[MZCJR_PATH_MAX];
    char user_dict_path[MZCJR_PATH_MAX];
    char study_path[MZCJR_PATH_MAX];
    uint8_t initialized;
    uint8_t suppress_lazy;
    uint8_t user_dict_state;    /* MZCJR_LAZY_* */
    uint8_t study_state;        /* MZCJR_LAZY_* */
} MzcjrContext;

static MzcjrContext *g_ctx;

/* コールバック経由の確実読み書き (短い転送はリトライ) */
static int io_read_exact(const mzcjr_config *io, int handle,
                         void *buf, long len) {
    long done = 0;
    while (done < len) {
        long n = io->read(handle, (uint8_t *)buf + done, len - done);
        if (n <= 0) return -1;
        done += n;
    }
    return 0;
}

static int io_write_all(const mzcjr_config *io, int handle,
                        const void *buf, long len) {
    long done = 0;
    while (done < len) {
        long n = io->write(handle, (const uint8_t *)buf + done, len - done);
        if (n <= 0) return -1;
        done += n;
    }
    return 0;
}

/* =========================================================
 * MC68000 向け連接コスト高速参照
 * バレルシフタ非搭載のため、pos_count=128 時は SWAP を併用
 * ========================================================= */
static inline int16_t get_conn_cost(const KkcDict *dict, uint8_t right_id, uint8_t left_id) {
    /* 連接表は int8 量子化して保持し、ここで元のスケールに戻す */
    return (int16_t)(dict->conn_matrix[((uint32_t)right_id * dict->pos_count) + left_id]
                     * KKC_CONN_QUANTIZE);
}

/* =========================================================
 * Shift_JIS 文字解析・32bitバケットキー生成
 * ========================================================= */
static inline int is_sjis_lead(uint8_t b) {
    return ((b >= 0x81 && b <= 0x9F) || (b >= 0xE0 && b <= 0xFC));
}

static inline uint16_t extract_sjis_char(const uint8_t *s, int len, int *step) {
    if (len <= 0) {
        *step = 0;
        return 0;
    }
    if (is_sjis_lead(s[0]) && len >= 2) {
        *step = 2;
        return (uint16_t)(((uint16_t)s[0] << 8) | s[1]);
    }
    *step = 1;
    return (uint16_t)s[0];
}

static uint32_t make_search_key32(const uint8_t *s, int rem_len) {
    int step1 = 0, step2 = 0;
    uint16_t ch1 = extract_sjis_char(s, rem_len, &step1);
    if (step1 == 0) return 0;
    uint16_t ch2 = extract_sjis_char(s + step1, rem_len - step1, &step2);
    return ((uint32_t)ch1 << 16) | (uint32_t)ch2;
}

/* =========================================================
 * バケットインデックス二分探索 (2文字一致 -> 1文字フォールバック)
 * ========================================================= */
static const BucketIndex *bsearch_bucket(const KkcDict *dict, uint32_t key32) {
    int low = 0;
    int high = (int)dict->bucket_count - 1;

    while (low <= high) {
        int mid = (low + high) >> 1;
        uint32_t k = dict->buckets[mid].key;
        if (k == key32) {
            return &dict->buckets[mid];
        } else if (k < key32) {
            low = mid + 1;
        } else {
            high = mid - 1;
        }
    }
    return NULL;
}

static const BucketIndex *find_bucket_2level(const KkcDict *dict, uint32_t key32) {
    /* 1. まず先頭2文字キーで検索 */
    const BucketIndex *b = bsearch_bucket(dict, key32);
    if (b != NULL) {
        return b;
    }
    /* 2. 下位16ビットをクリアして1文字バケットにフォールバック (68000では CLR.W) */
    uint32_t key1 = key32 & 0xFFFF0000UL;
    if (key1 != key32) {
        return bsearch_bucket(dict, key1);
    }
    return NULL;
}

static uint32_t bucket_length(const KkcDict *dict, const BucketIndex *bkt) {
    long idx = bkt - dict->buckets;
    uint32_t next_offset = (idx + 1 < dict->bucket_count)
        ? dict->buckets[idx + 1].offset
        : dict->file_size;
    return next_offset - bkt->offset;
}

/*
 * m68k_kkc.c (Part 2/3)
 */

/* =========================================================
 * 辞書のオープンとインデックス・連接表のRAMロード
 * ========================================================= */
static int kkc_open_dict(KkcDict *dict, const char *path) {
    uint8_t hdr[KKC_HEADER_SIZE];
    uint32_t matrix_off, index_off, word_off;
    const mzcjr_config *io = dict->io;

    dict->handle = io->open(path);
    if (dict->handle < 0) {
        return -1;
    }
#define OPEN_FAIL(code) do { io->close(dict->handle); dict->handle = -1; \
                             return (code); } while (0)

    /* ファイルサイズ取得 (末尾へシークした位置) */
    {
        long fsize = io->seek(dict->handle, 0, 2);
        if (fsize <= 0) OPEN_FAIL(-9);
        dict->file_size = (uint32_t)fsize;
    }
    if (io->seek(dict->handle, 0, 0) < 0 ||
        io_read_exact(io, dict->handle, hdr, KKC_HEADER_SIZE) != 0) {
        OPEN_FAIL(-2);
    }
    if (memcmp(hdr, KKC_MAGIC, 4) != 0) {
        OPEN_FAIL(-3);
    }
    dict->version = read_be16(hdr + 4);
    if (dict->version < 1 || dict->version > KKC_VERSION) {
        OPEN_FAIL(-3);
    }

    dict->pos_count       = read_be16(hdr + 6);
    dict->bucket_count    = read_be16(hdr + 8);
    dict->skip_threshold  = (dict->version >= 2) ? read_be16(hdr + 10) : 0;
    matrix_off            = read_be32(hdr + 12);
    index_off             = read_be32(hdr + 16);
    word_off              = read_be32(hdr + 20);
    dict->max_bucket_size = read_be32(hdr + 24);

    if (dict->pos_count > KKC_MAX_POS_COUNT) {
        OPEN_FAIL(-4);  /* 品詞数が上限超過: -DKKC_MAX_POS_COUNT を上げる */
    }
    if (dict->bucket_count > KKC_MAX_BUCKETS) {
        OPEN_FAIL(-7);  /* バケット数が上限超過: -DKKC_MAX_BUCKETS を上げる */
    }

    /* 連接コスト表のロード (v4 は int8、旧形式は int16 を量子化して保持) */
    {
        size_t mat_elems = (size_t)dict->pos_count * dict->pos_count;
        if (io->seek(dict->handle, (long)matrix_off, 0) < 0) OPEN_FAIL(-5);
        if (dict->version >= 4) {
            if (io_read_exact(io, dict->handle, dict->conn_matrix,
                              (long)mat_elems) != 0) {
                OPEN_FAIL(-5);
            }
        } else {
            size_t done = 0;
            while (done < mat_elems) {
                size_t chunk = mat_elems - done;
                if (chunk > KKC_WORK_BUF_SIZE / 2) chunk = KKC_WORK_BUF_SIZE / 2;
                if (io_read_exact(io, dict->handle, dict->work_buf,
                                  (long)chunk * 2) != 0) {
                    OPEN_FAIL(-5);
                }
                for (size_t i = 0; i < chunk; i++) {
                    int32_t q = (read_be16s(dict->work_buf + i * 2) +
                                 KKC_CONN_QUANTIZE / 2) / KKC_CONN_QUANTIZE;
                    if (q > 127) q = 127;
                    if (q < -128) q = -128;
                    dict->conn_matrix[done + i] = (int8_t)q;
                }
                done += chunk;
            }
        }
    }

    /* バケットインデックスのロード (RAM へは key/offset のみ保持) */
    if (io->seek(dict->handle, (long)index_off, 0) < 0) OPEN_FAIL(-6);
    {
        uint32_t prev_key = 0;
        uint32_t prev_end = word_off;
        uint16_t done = 0;
        while (done < dict->bucket_count) {
            uint16_t chunk = (uint16_t)(dict->bucket_count - done);
            if (chunk > KKC_WORK_BUF_SIZE / 12) chunk = KKC_WORK_BUF_SIZE / 12;
            if (io_read_exact(io, dict->handle, dict->work_buf,
                              (long)chunk * 12) != 0) {
                OPEN_FAIL(-6);
            }
            for (uint16_t i = 0; i < chunk; i++) {
                const uint8_t *raw = dict->work_buf + i * 12;
                uint32_t key    = read_be32(raw + 0);
                uint32_t offset = read_be32(raw + 4);
                uint32_t length = read_be32(raw + 8);
                /*
                 * 長さを次 offset から導出する前提の検証:
                 * キー昇順、バケットが word_off から隙間なく並び、
                 * 末尾がファイル終端に一致すること。
                 */
                if (((done + i) > 0 && key <= prev_key) ||
                    offset != prev_end ||
                    (offset & 1) != 0 || (length & 1) != 0 ||
                    length > dict->max_bucket_size) {
                    OPEN_FAIL(-9);
                }
                dict->buckets[done + i].key    = key;
                dict->buckets[done + i].offset = offset;
                prev_key = key;
                prev_end = offset + length;
            }
            done = (uint16_t)(done + chunk);
        }
        if (dict->bucket_count > 0 && prev_end != dict->file_size) {
            OPEN_FAIL(-9);
        }
    }

    dict->fp_pos = 0xFFFFFFFFU;
    return 0;
#undef OPEN_FAIL
}

static void kkc_close_dict(KkcDict *dict) {
    if (dict->handle >= 0) {
        dict->io->close(dict->handle);
        dict->handle = -1;
    }
}

/* =========================================================
 * ラティスノード追加ヘルパ
 * ========================================================= */
/*
 * surf が NULL の場合は表記 = 入力文字列 [start_pos, end_pos) として扱い、
 * プールを消費しない (未登録語フォールバックと、表記=読みの単語用)。
 * これによりプール枯渇時でもフォールバック経路は常に確保される。
 */
static void add_lattice_node(KkcWorkspace *ws, uint8_t start_pos, uint8_t end_pos,
                             uint8_t lid, uint8_t rid, int16_t cost,
                             const uint8_t *surf, uint8_t surf_len) {
    if (ws->node_used >= ws->node_limit) {
        /* 満杯: 以降の走査・読み込みは無駄なので打ち切る
         * (単パス時は2パス作り直しの合図にもなる) */
        ws->node_overflow = 1;
        return;
    }
    uint16_t surf_off = KKC_SURF_INPUT;
    if (surf != NULL) {
        if (surf_len > 63) {
            surf_len = 63;
        }
        if ((uint32_t)ws->surface_used + surf_len > KKC_SURFACE_POOL_SIZE) {
            return;  /* 表記プール枯渇: この候補は諦める */
        }
        surf_off = ws->surface_used;
        memcpy(ws->surface_pool + surf_off, surf, surf_len);
        ws->surface_used = (uint16_t)(ws->surface_used + surf_len);
    }
    uint16_t idx = ws->node_used++;
    LatticeNode *n = &ws->node_pool[idx];
    n->start_pos = start_pos;
    n->end_pos   = end_pos;
    n->left_id   = lid;
    n->right_id  = rid;
    n->word_cost = cost;
    n->surf_len  = surf_len;
    n->pad       = ws->scan_pass;
    n->surf_off  = surf_off;
    n->next_idx  = ws->pos_heads[start_pos];
    ws->pos_heads[start_pos] = idx;
}

/* =========================================================
 * ゼロコピー辞書ブロック走査 & ラティス構築
 * ========================================================= */


/*
 * 辞書ファイルの直接読み込み (キャッシュ対象外の範囲用)。
 * stat_read_bytes / stat_seeks は実ディスク分を数える。
 */
static size_t dict_read_direct(KkcDict *dict, uint32_t offset, uint8_t *buf, size_t len) {
    if (dict->fp_pos != offset) {
        if (dict->io->seek(dict->handle, (long)offset, 0) < 0) {
            dict->fp_pos = 0xFFFFFFFFU;
            return 0;
        }
        dict->stat_seeks++;
    }
    size_t got = 0;
    while (got < len) {
        long n = dict->io->read(dict->handle, buf + got, (long)(len - got));
        if (n <= 0) break;
        got += (size_t)n;
    }
    dict->fp_pos = offset + (uint32_t)got;
    dict->stat_read_bytes += (uint32_t)got;
    return got;
}

#if KKC_CACHE_SIZE > 0
/*
 * バケットキャッシュ: 索引付きバケットの「ヘッダ+索引+先頭セクション」と
 * 小さいバケット全体をアリーナに保持する。チャンク列の走査データは
 * 再利用率が低く作業集合も大きいためキャッシュしない (実測で逆効果)。
 * アリーナが満杯になったら全体を破棄する単純方式。
 */
static const uint8_t *cache_get(KkcDict *dict, uint32_t key, uint16_t *len_out) {
    for (int i = 0; i < KKC_CACHE_ENTRIES; i++) {
        KkcCacheEntry *e = &dict->cache_entries[i];
        if (e->len > 0 && e->key == key) {
            e->age = ++dict->cache_clock;
            *len_out = e->len;
            return dict->cache_arena + e->off;
        }
    }
    return NULL;
}

static void cache_put(KkcDict *dict, uint32_t key, const uint8_t *data, uint16_t len) {
    if (len == 0 || len > KKC_CACHE_SIZE) return;
    if ((uint32_t)dict->cache_used + len > KKC_CACHE_SIZE) {
        memset(dict->cache_entries, 0, sizeof(dict->cache_entries));
        dict->cache_used = 0;
    }
    KkcCacheEntry *slot = NULL;
    for (int i = 0; i < KKC_CACHE_ENTRIES; i++) {
        if (dict->cache_entries[i].len == 0) {
            slot = &dict->cache_entries[i];
            break;
        }
        if (slot == NULL || dict->cache_entries[i].age < slot->age) {
            slot = &dict->cache_entries[i];
        }
    }
    slot->key = key;
    slot->off = dict->cache_used;
    slot->len = len;
    slot->age = ++dict->cache_clock;
    memcpy(dict->cache_arena + slot->off, data, len);
    dict->cache_used = (uint16_t)(dict->cache_used + ((len + 1) & ~1U));
}
#endif

/* =========================================================
 * 変換学習 (/L): 読み+表記へのコストボーナス
 * ========================================================= */
/* 乗算なしハッシュ (h = h*33 + c)。MC68000 には 32bit 乗算命令が
 * 無く、FNV-1a の乗算は __mulsi3 呼び出しになるため避ける。
 * テーブル配置は内部のみで、学習ファイル形式には影響しない
 * (保存行順はスロット順のため変わるが、内容は同一)。 */
static uint32_t learn_hash(const uint8_t *yomi, int ylen,
                           const uint8_t *surf, int slen) {
    uint32_t h = 2166136261U;
    for (int i = 0; i < ylen; i++) h = (h << 5) - h + yomi[i];
    h = (h << 5) - h + 0xFF;
    for (int i = 0; i < slen; i++) h = (h << 5) - h + surf[i];
    return h;
}

static KkcLearnEntry *learn_find(KkcDict *dict, const uint8_t *yomi, int ylen,
                                 const uint8_t *surf, int slen, int for_insert) {
    if (ylen > KKC_LEARN_MAX_LEN || slen > KKC_LEARN_MAX_LEN) return NULL;
    uint32_t mask = KKC_LEARN_ENTRIES - 1;
    uint32_t idx = learn_hash(yomi, ylen, surf, slen) & mask;
    KkcLearnEntry *oldest = NULL;
    for (uint32_t i = 0; i < KKC_LEARN_ENTRIES; i++) {
        KkcLearnEntry *e = &dict->learn[(idx + i) & mask];
        if (e->yomi_len == 0) return for_insert ? e : NULL;
        if (e->yomi_len == ylen && e->surf_len == slen &&
            memcmp(e->yomi, yomi, (size_t)ylen) == 0 &&
            memcmp(e->surf, surf, (size_t)slen) == 0) {
            return e;
        }
        if (!oldest || e->last_used < oldest->last_used) oldest = e;
    }
    return for_insert ? oldest : NULL;  /* 満杯時は最古を追い出す */
}

/* learn_bonus 事前フィルタの混合索引。ビットが立っていなければ
 * 学習表に該当エントリは無いので、ハッシュ計算ごと省略できる。
 * ガードは関数内に置く (ylen<=0 でも安全に呼べる)。 */
static uint8_t learn_filter_idx(const uint8_t *yomi, int ylen,
                                const uint8_t *surf, int slen) {
    if (ylen <= 0) return 0;
    return (uint8_t)(yomi[0] ^ yomi[ylen - 1] ^ (ylen << 4) ^
                     (slen > 0 ? surf[0] ^ surf[slen - 1] : 0) ^
                     (slen << 1));
}
static void learn_filter_set(KkcDict *dict, const uint8_t *yomi, int ylen,
                             const uint8_t *surf, int slen) {
    if (ylen > 0) {
        uint8_t c = learn_filter_idx(yomi, ylen, surf, slen);
        dict->learn_filter[c >> 3] |= (uint8_t)(1u << (c & 7));
    }
}
static int learn_bonus(KkcDict *dict, const uint8_t *yomi, int ylen,
                       const uint8_t *surf, int slen) {
    if (ylen <= 0) return 0;
    {
        uint8_t c = learn_filter_idx(yomi, ylen, surf, slen);
        if (!(dict->learn_filter[c >> 3] & (1u << (c & 7))))
            return 0;
    }
    KkcLearnEntry *e = learn_find(dict, yomi, ylen, surf, slen, 0);
    return e ? e->bonus : 0;
}

/* 1かな助詞の読みか (はへをにがもとのでかやよね、SJIS 2バイト)。
 * これらは文脈で表記が決まる機能語なので学習ボーナスを抑える。 */
static int is_particle_yomi(const uint8_t *yomi, int ylen) {
    static const uint8_t particles[][2] = {
        {0x82, 0xCD}, /* は */ {0x82, 0xD6}, /* へ */
        {0x82, 0xF0}, /* を */ {0x82, 0xC9}, /* に */
        {0x82, 0xAA}, /* が */ {0x82, 0xE0}, /* も */
        {0x82, 0xC6}, /* と */ {0x82, 0xCC}, /* の */
        {0x82, 0xC5}, /* で */ {0x82, 0xA9}, /* か */
        {0x82, 0xE2}, /* や */ {0x82, 0xE6}, /* よ */
        {0x82, 0xCB}, /* ね */
    };
    if (ylen != 2) return 0;
    for (size_t i = 0; i < sizeof(particles) / sizeof(particles[0]); i++) {
        if (yomi[0] == particles[i][0] && yomi[1] == particles[i][1])
            return 1;
    }
    return 0;
}

/* 読み+表記に対する学習ボーナス上限。1かな助詞は低く抑える
 * (既存ファイルの は->葉8000 等も読み込み時にここへ寄せる)。
 * かな表記 (は->は) だけ上限を高くし、選び直しによる回復が
 * 学習済み文脈でも届くようにする。 */
static int learn_bonus_cap(const uint8_t *yomi, int ylen,
                           const uint8_t *surf, int slen) {
    if (!is_particle_yomi(yomi, ylen)) return KKC_LEARN_BONUS_MAX;
    if (ylen == slen && memcmp(yomi, surf, (size_t)ylen) == 0)
        return KKC_PARTICLE_KANA_MAX;
    return KKC_PARTICLE_BONUS_MAX;
}

/* 読み+表記を学習する。既存ならボーナスを増やす。
 * 1かな助詞のかな確定 (読み=表記) は小さい初期ボーナスから
 * 始める。それ以外の1かな助詞も上限1000で頭打ちになる。 */
static int kkc_learn_add(KkcDict *dict, const char *yomi_sjis, const char *surf_sjis) {
    int ylen = (int)strlen(yomi_sjis);
    int slen = (int)strlen(surf_sjis);
    int particle = is_particle_yomi((const uint8_t *)yomi_sjis, ylen);
    int kana = particle && ylen == slen &&
               memcmp(yomi_sjis, surf_sjis, (size_t)ylen) == 0;
    int cap = learn_bonus_cap((const uint8_t *)yomi_sjis, ylen,
                              (const uint8_t *)surf_sjis, slen);
    KkcLearnEntry *e = learn_find(dict, (const uint8_t *)yomi_sjis, ylen,
                                  (const uint8_t *)surf_sjis, slen, 1);
    if (!e) return -1;
    if (e->yomi_len == ylen && e->surf_len == slen &&
        memcmp(e->yomi, yomi_sjis, (size_t)ylen) == 0 &&
        memcmp(e->surf, surf_sjis, (size_t)slen) == 0) {
        int b = e->bonus + (kana ? KKC_PARTICLE_BONUS_STEP
                                 : KKC_LEARN_BONUS_STEP);
        e->bonus = (uint16_t)(b > cap ? cap : b);
    } else {
        e->yomi_len = (uint8_t)ylen;
        e->surf_len = (uint8_t)slen;
        e->bonus = (uint16_t)(kana ? KKC_PARTICLE_BONUS
                                   : KKC_LEARN_BONUS);
        if (e->bonus > cap) e->bonus = (uint16_t)cap;
        memcpy(e->yomi, yomi_sjis, (size_t)ylen);
        memcpy(e->surf, surf_sjis, (size_t)slen);
    }
    learn_filter_set(dict, (const uint8_t *)yomi_sjis, ylen,
                         (const uint8_t *)surf_sjis, slen);
    e->last_used = ++dict->learn_clock;
    dict->learn_dirty = 1;
    return 0;
}

/* 1かな読みで別表記を確定したとき、同じ読みの競合エントリを
 * 減衰させる (境界学習の競合減衰と同方式)。誤って育った
 * は->葉 のような固定化から、選び直すたびに回復するための
 * 逃げ道。対象を1かな読みに限るのは、同音異義語の学習を
 * 文脈違いの確定で一気に削らないため。ボーナスが尽きた
 * エントリは 0 にして残す (ハッシュ表の探査連鎖を切らない
 * ため削除はせず、書き出し時に bonus=0 の行を省く)。 */
static void learn_decay_competitors(KkcDict *dict,
                                    const uint8_t *yomi, int ylen,
                                    const uint8_t *surf, int slen) {
    if (ylen != 2) return;  /* 1かな (SJIS 2バイト) のみ */
    for (int i = 0; i < KKC_LEARN_ENTRIES; i++) {
        KkcLearnEntry *e = &dict->learn[i];
        if (e->yomi_len != ylen || e->bonus == 0) continue;
        if (memcmp(e->yomi, yomi, (size_t)ylen) != 0) continue;
        if (e->surf_len == slen &&
            memcmp(e->surf, surf, (size_t)slen) == 0) {
            continue;  /* 確定した表記自身 */
        }
        e->bonus = (uint16_t)(e->bonus <= KKC_LEARN_DECAY
                                  ? 0 : e->bonus - KKC_LEARN_DECAY);
        dict->learn_dirty = 1;
    }
}


/* =========================================================
 * 文節区切り学習: 境界表の操作
 * ========================================================= */
static KkcBoundaryEntry *boundary_find(KkcDict *dict,
                                       const uint8_t *yomi, int ylen,
                                       const uint8_t *next, int nlen) {
    for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
        KkcBoundaryEntry *e = &dict->boundary[i];
        if (e->yomi_len == ylen && e->next_len == nlen &&
            memcmp(e->yomi, yomi, (size_t)ylen) == 0 &&
            (nlen == 0 || memcmp(e->next, next, (size_t)nlen) == 0)) {
            return e;
        }
    }
    return NULL;
}

/* 境界を表へ入れる。bonus >= 0 ならその値で上書き (ファイル
 * 読み込み用)、bonus < 0 なら新規4000/再学習+1000 (上限8000)。
 * 満杯時は最古を追い出す。戻り値 0 / -1 (長さ超過)。 */
static int boundary_insert(KkcDict *dict,
                           const uint8_t *yomi, int ylen,
                           const uint8_t *next, int nlen,
                           const uint8_t *surf, int slen,
                           int bonus) {
    if (ylen <= 0 || ylen > KKC_BOUNDARY_MAX_YOMI ||
        nlen < 0 || nlen > KKC_BOUNDARY_MAX_NEXT ||
        slen < 0 || slen > KKC_BOUNDARY_MAX_SURF) {
        return -1;
    }
    KkcBoundaryEntry *e = boundary_find(dict, yomi, ylen, next, nlen);
    if (!e) {
        KkcBoundaryEntry *oldest = NULL;
        for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
            KkcBoundaryEntry *c = &dict->boundary[i];
            if (c->yomi_len == 0) { e = c; break; }
            if (!oldest || c->last_used < oldest->last_used)
                oldest = c;
        }
        if (!e) e = oldest;
        memset(e, 0, sizeof(*e));
        e->yomi_len = (uint8_t)ylen;
        e->next_len = (uint8_t)nlen;
        memcpy(e->yomi, yomi, (size_t)ylen);
        if (nlen > 0) memcpy(e->next, next, (size_t)nlen);
        e->bonus = KKC_BOUNDARY_BONUS;
    } else if (bonus < 0) {
        int b = e->bonus + KKC_BOUNDARY_BONUS_STEP;
        e->bonus = (uint16_t)(b > KKC_BOUNDARY_BONUS_MAX ?
                              KKC_BOUNDARY_BONUS_MAX : b);
    }
    if (bonus >= 0) {
        e->bonus = (uint16_t)(bonus > KKC_BOUNDARY_BONUS_MAX ?
                              KKC_BOUNDARY_BONUS_MAX : bonus);
    }
    e->surf_len = (uint8_t)slen;
    if (slen > 0) memcpy(e->surf, surf, (size_t)slen);
    e->last_used = ++dict->boundary_clock;
    dict->learn_dirty = 1;
    return 0;
}

/* 新しい境界と競合する既存境界を減衰させる。競合とは、同じ
 * 読み列に対してより長い/短いスパンで切る境界のこと:
 *  - 旧読みが新読みの接頭辞で、旧の次先頭が新読みの続きに一致
 *  - 新読みが旧読みの接頭辞で、新の次先頭が旧読みの続きに一致
 * 逆方向へ切り直して確定したときに、古い切り方が残り続けない
 * ための逃げ道。ボーナスが尽きたら削除する。 */
static void boundary_decay_conflicts(KkcDict *dict,
                                     const uint8_t *yomi, int ylen,
                                     const uint8_t *next, int nlen) {
    for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
        KkcBoundaryEntry *e = &dict->boundary[i];
        int conflict = 0;
        if (e->yomi_len == 0) continue;
        if (e->yomi_len == ylen && e->next_len == nlen &&
            memcmp(e->yomi, yomi, (size_t)ylen) == 0 &&
            (nlen == 0 || memcmp(e->next, next, (size_t)nlen) == 0)) {
            continue;  /* 自分自身 */
        }
        if (e->yomi_len < ylen &&
            memcmp(e->yomi, yomi, e->yomi_len) == 0 &&
            e->next_len <= ylen - e->yomi_len &&
            (e->next_len == 0 ||
             memcmp(e->next, yomi + e->yomi_len,
                    e->next_len) == 0)) {
            conflict = 1;
        } else if (ylen < e->yomi_len &&
                   memcmp(yomi, e->yomi, (size_t)ylen) == 0 &&
                   nlen <= e->yomi_len - ylen &&
                   (nlen == 0 ||
                    memcmp(next, e->yomi + ylen,
                           (size_t)nlen) == 0)) {
            conflict = 1;
        }
        if (!conflict) continue;
        if (e->bonus <= KKC_BOUNDARY_DECAY) {
            memset(e, 0, sizeof(*e));
        } else {
            e->bonus = (uint16_t)(e->bonus - KKC_BOUNDARY_DECAY);
        }
        dict->learn_dirty = 1;
    }
}

/* 境界を学習する (競合減衰つき)。 */
static int boundary_learn(KkcDict *dict,
                          const uint8_t *yomi, int ylen,
                          const uint8_t *next, int nlen,
                          const uint8_t *surf, int slen) {
    int rc = boundary_insert(dict, yomi, ylen, next, nlen,
                             surf, slen, -1);
    if (rc == 0) boundary_decay_conflicts(dict, yomi, ylen, next, nlen);
    return rc;
}

/* 学習ファイルを読み込む (その都度オープンして閉じる)。
 * 形式は 1行 "読み<TAB>表記<TAB>ボーナス" (単語学習) または
 * "読み<TAB>表記<TAB>ボーナス<TAB>次文節先頭" (文節区切り学習。
 * 4フィールド目がある行が境界行。旧版は単語行として読む)。
 * 戻り値は読み込み件数、
 * オープン失敗時は -1 (ファイル無しも含む。呼び出し側で状態保持)。 */
static int kkc_learn_load(MzcjrContext *ctx) {
    KkcDict *dict = &ctx->dict;
    const mzcjr_config *io = dict->io;
    int handle = io->open(ctx->study_path);
    if (handle < 0) return -1;
    int loaded = 0;
    char line[128];
    int line_len = 0;
    uint8_t chunk[256];
    long n;
    int eof = 0;
    while (!eof) {
        n = io->read(handle, chunk, sizeof(chunk));
        if (n <= 0) { n = 0; eof = 1; }
        for (long i = 0; i <= n; i++) {
            int at_end = (i == n);
            if (!at_end && chunk[i] != '\n') {
                if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = (char)chunk[i];
                }
                continue;
            }
            /* チャンク末尾では行を処理しない (256バイト境界を
             * またぐ行が分割・消失し、書き戻しで損傷する)。
             * 未完成行の処理は EOF 時の最終行だけ。 */
            if (at_end && !eof) continue;
            if (!at_end || line_len > 0) {
                /* 1行分を処理する (末尾の改行なし行も含む) */
                line[line_len] = '\0';
                if (line_len > 0 && line[line_len - 1] == '\r') {
                    line[--line_len] = '\0';
                }
                char *t1 = NULL, *t2 = NULL, *t3 = NULL;
                for (char *p = line; *p; p++) {
                    if (*p == '\t') {
                        if (!t1) t1 = p;
                        else if (!t2) t2 = p;
                        else { t3 = p; break; }
                    }
                }
                if (t1 && t2) {
                    *t1 = '\0';
                    *t2 = '\0';
                    if (t3) *t3 = '\0';
                    int bonus = 0;
                    const char *bp = t2 + 1;
                    int neg = 0;
                    if (*bp == '-') { neg = 1; bp++; }
                    while (*bp >= '0' && *bp <= '9') {
                        bonus = bonus * 10 + (*bp++ - '0');
                    }
                    if (neg) bonus = -bonus;
                    int ylen = (int)strlen(line);
                    int slen = (int)strlen(t1 + 1);
                    if (t3) {
                        /* 文節区切り学習の行 */
                        if (boundary_insert(dict,
                                (const uint8_t *)line, ylen,
                                (const uint8_t *)(t3 + 1),
                                (int)strlen(t3 + 1),
                                (const uint8_t *)(t1 + 1), slen,
                                bonus) == 0) {
                            loaded++;
                        }
                    } else {
                    KkcLearnEntry *e = learn_find(dict,
                        (const uint8_t *)line, ylen,
                        (const uint8_t *)(t1 + 1), slen, 1);
                    if (e) {
                        int cap = learn_bonus_cap(
                            (const uint8_t *)line, ylen,
                            (const uint8_t *)(t1 + 1), slen);
                        e->yomi_len = (uint8_t)ylen;
                        e->surf_len = (uint8_t)slen;
                        e->bonus = (uint16_t)(bonus < 0 ? 0 :
                            bonus > cap ? cap : bonus);
                        memcpy(e->yomi, line, (size_t)ylen);
                        memcpy(e->surf, t1 + 1, (size_t)slen);
                        learn_filter_set(dict,
                            (const uint8_t *)line, ylen,
                            (const uint8_t *)(t1 + 1), slen);
                        e->last_used = ++dict->learn_clock;
                        loaded++;
                    }
                    }
                }
                line_len = 0;
            }
        }
    }
    io->close(handle);
    dict->learn_dirty = 0;
    return loaded;
}

/* 学習ファイルを書き出す (その都度オープンして閉じる)。
 * 無ければ新規作成する。戻り値は保存件数、失敗時 -1。 */
static int kkc_learn_save(MzcjrContext *ctx) {
    KkcDict *dict = &ctx->dict;
    const mzcjr_config *io = dict->io;
    int handle = io->open_rw(ctx->study_path, 1);
    if (handle < 0) return -1;
    int saved = 0;
    for (int i = 0; i < KKC_LEARN_ENTRIES; i++) {
        KkcLearnEntry *e = &dict->learn[i];
        /* bonus=0 は競合減衰で尽きたエントリ。ファイルには
         * 残さない (メモリ上はハッシュ探査のため保持する) */
        if (e->yomi_len == 0 || e->bonus == 0) continue;
        char num[16];
        int num_len = 0;
        unsigned int v = e->bonus;
        char rev[8];
        int rev_len = 0;
        if (v == 0) rev[rev_len++] = '0';
        while (v > 0) { rev[rev_len++] = (char)('0' + v % 10); v /= 10; }
        num[num_len++] = '\t';
        while (rev_len > 0) num[num_len++] = rev[--rev_len];
        num[num_len++] = '\n';
        if (io_write_all(io, handle, e->yomi, e->yomi_len) != 0 ||
            io_write_all(io, handle, "\t", 1) != 0 ||
            io_write_all(io, handle, e->surf, e->surf_len) != 0 ||
            io_write_all(io, handle, num, num_len) != 0) {
            io->close(handle);
            return -1;
        }
        saved++;
    }
    /* 文節区切り学習: "読み<TAB>表記<TAB>ボーナス<TAB>次先頭" */
    for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
        KkcBoundaryEntry *e = &dict->boundary[i];
        if (e->yomi_len == 0) continue;
        char num[16];
        int num_len = 0;
        unsigned int v = e->bonus;
        char rev[8];
        int rev_len = 0;
        if (v == 0) rev[rev_len++] = '0';
        while (v > 0) { rev[rev_len++] = (char)('0' + v % 10); v /= 10; }
        num[num_len++] = '\t';
        while (rev_len > 0) num[num_len++] = rev[--rev_len];
        num[num_len++] = '\t';
        if (io_write_all(io, handle, e->yomi, e->yomi_len) != 0 ||
            io_write_all(io, handle, "\t", 1) != 0 ||
            io_write_all(io, handle, e->surf, e->surf_len) != 0 ||
            io_write_all(io, handle, num, num_len) != 0 ||
            (e->next_len > 0 &&
             io_write_all(io, handle, e->next, e->next_len) != 0) ||
            io_write_all(io, handle, "\n", 1) != 0) {
            io->close(handle);
            return -1;
        }
        saved++;
    }
    io->close(handle);
    dict->learn_dirty = 0;
    return saved;
}

/* =========================================================
 * ユーザー辞書 (MUSERDIC.TXT) の読み込み・書き戻し・注入
 * ファイルは開きっぱなしにせず、load/save 時にその都度
 * オープンして閉じる (ドライブ名変更対策)。
 * ========================================================= */

/* 品詞ラベル文字列 -> 分類。NULL・空・未知ラベルは名詞扱い
 * (手編集ミスでその行を無効化しない)。 */
static int user_pos_from_label(const char *label) {
    if (!label || !label[0]) return KKC_USER_POS_NOUN;
    for (int i = 0; i < KKC_USER_POS_COUNT; i++) {
        if (strcmp(label, kkc_user_pos_label[i]) == 0) return i;
    }
    return KKC_USER_POS_NOUN;
}

static uint8_t user_cluster(const KkcDict *dict, int pos) {
    uint8_t id = kkc_user_pos_cluster[pos];
    if (id < dict->pos_count) return id;
    id = kkc_user_pos_cluster[KKC_USER_POS_NOUN];
    return (id < dict->pos_count) ? id : POS_BOS_EOS;
}

static int user_find(const KkcDict *dict, const char *yomi, int ylen,
                     const char *surf, int slen) {
    for (int i = 0; i < dict->user_count; i++) {
        const KkcUserEntry *e = &dict->user[i];
        if (e->yomi_len == ylen && e->surf_len == slen &&
            memcmp(dict->user_pool + e->yomi_off, yomi, (size_t)ylen) == 0 &&
            memcmp(dict->user_pool + e->surf_off, surf, (size_t)slen) == 0) {
            return i;
        }
    }
    return -1;
}

/* 削除で生じたプールの隙間を詰める。エントリ順とプール内の
 * 文字列順は常に一致する (追加は末尾、削除は詰め) ため、
 * 前方への memmove で安全に圧縮できる。 */
static void user_pool_compact(KkcDict *dict) {
    uint16_t used = 0;
    for (int i = 0; i < dict->user_count; i++) {
        KkcUserEntry *e = &dict->user[i];
        memmove(dict->user_pool + used, dict->user_pool + e->yomi_off,
                e->yomi_len);
        e->yomi_off = used;
        used = (uint16_t)(used + e->yomi_len);
        memmove(dict->user_pool + used, dict->user_pool + e->surf_off,
                e->surf_len);
        e->surf_off = used;
        used = (uint16_t)(used + e->surf_len);
    }
    dict->user_pool_used = used;
}

/* 表へ1件追加する。既存の読み+表記は品詞だけ更新する。
 * 戻り値: 0=成功, -1=不正な長さ, -3=表/プール満杯 */
static int user_add_entry(KkcDict *dict, const char *yomi, int ylen,
                          const char *surf, int slen, int pos) {
    if (ylen <= 0 || ylen > KKC_USER_MAX_LEN ||
        slen <= 0 || slen > KKC_USER_MAX_LEN) {
        return -1;
    }
    int idx = user_find(dict, yomi, ylen, surf, slen);
    if (idx >= 0) {
        dict->user[idx].pos = (uint8_t)pos;
        return 0;
    }
    if (dict->user_count >= KKC_USER_ENTRIES) return -3;
    if ((uint32_t)dict->user_pool_used + ylen + slen > KKC_USER_POOL_SIZE) {
        user_pool_compact(dict);
        if ((uint32_t)dict->user_pool_used + ylen + slen >
            KKC_USER_POOL_SIZE) {
            return -3;
        }
    }
    KkcUserEntry *e = &dict->user[dict->user_count++];
    e->yomi_off = dict->user_pool_used;
    memcpy(dict->user_pool + e->yomi_off, yomi, (size_t)ylen);
    dict->user_pool_used = (uint16_t)(dict->user_pool_used + ylen);
    e->surf_off = dict->user_pool_used;
    memcpy(dict->user_pool + e->surf_off, surf, (size_t)slen);
    dict->user_pool_used = (uint16_t)(dict->user_pool_used + slen);
    e->yomi_len = (uint8_t)ylen;
    e->surf_len = (uint8_t)slen;
    e->pos = (uint8_t)pos;
    e->pad = 0;
    return 0;
}

/* ユーザー辞書を読み込む。無ければ空ファイルを作成する。
 * 戻り値は読み込み件数、オープン/作成失敗時は -1。
 * 上限超過分は読み込みを打ち切り user_truncated に残す。 */
static int user_load(MzcjrContext *ctx) {
    KkcDict *dict = &ctx->dict;
    const mzcjr_config *io = dict->io;
    int handle = io->open(ctx->user_dict_path);
    if (handle < 0) {
        /* 無ければ空で新規作成する */
        handle = io->open_rw(ctx->user_dict_path, 1);
        if (handle < 0) return -1;
        io->close(handle);
        dict->user_count = 0;
        dict->user_pool_used = 0;
        dict->user_truncated = 0;
        dict->user_dirty = 0;
        return 0;
    }
    dict->user_count = 0;
    dict->user_pool_used = 0;
    dict->user_truncated = 0;
    char line[128];
    int line_len = 0;
    int line_overflow = 0;
    uint8_t chunk[256];
    int eof = 0;
    int truncated = 0;
    while (!eof && !truncated) {
        long n = io->read(handle, chunk, sizeof(chunk));
        if (n <= 0) { n = 0; eof = 1; }
        for (long i = 0; i <= n && !truncated; i++) {
            int at_end = (i == n);
            if (!at_end && chunk[i] != '\n') {
                if (line_len < (int)sizeof(line) - 1) {
                    line[line_len++] = (char)chunk[i];
                } else {
                    line_overflow = 1;
                }
                continue;
            }
            /* チャンク末尾では行を処理しない (学習ファイルと
             * 同じ256バイト境界バグ対策。EOF時の最終行のみ) */
            if (at_end && !eof) continue;
            if (at_end && line_len == 0 && !line_overflow) continue;
            /* 1行分を処理する (末尾の改行なし行も含む) */
            line[line_len] = '\0';
            while (line_len > 0 &&
                   (line[line_len - 1] == '\r' ||
                    line[line_len - 1] == ' ' ||
                    line[line_len - 1] == '\t')) {
                line[--line_len] = '\0';
            }
            if (!line_overflow && line_len > 0 && line[0] != '#') {
                char *t1 = NULL, *t2 = NULL;
                for (char *p = line; *p; p++) {
                    if (*p == '\t') {
                        if (!t1) t1 = p;
                        else if (!t2) { t2 = p; break; }
                    }
                }
                if (t1) {
                    *t1 = '\0';
                    const char *label = NULL;
                    if (t2) {
                        *t2 = '\0';
                        label = t2 + 1;
                    }
                    int rc = user_add_entry(dict, line, (int)strlen(line),
                                            t1 + 1, (int)strlen(t1 + 1),
                                            user_pos_from_label(label));
                    if (rc == -3) {
                        dict->user_truncated = 1;
                        truncated = 1;
                    }
                    /* rc == -1 (長すぎる等) の行は読み飛ばす */
                }
            }
            line_len = 0;
            line_overflow = 0;
        }
    }
    io->close(handle);
    dict->user_dirty = 0;
    return dict->user_count;
}

/* ユーザー辞書全体を書き戻す (その都度オープンして閉じる)。
 * コメント行は保持されない。戻り値は保存件数、失敗時 -1。 */
static int user_save(MzcjrContext *ctx) {
    KkcDict *dict = &ctx->dict;
    const mzcjr_config *io = dict->io;
    int handle = io->open_rw(ctx->user_dict_path, 1);
    if (handle < 0) return -1;
    for (int i = 0; i < dict->user_count; i++) {
        const KkcUserEntry *e = &dict->user[i];
        const char *label = kkc_user_pos_label[e->pos];
        if (io_write_all(io, handle, dict->user_pool + e->yomi_off,
                         e->yomi_len) != 0 ||
            io_write_all(io, handle, "\t", 1) != 0 ||
            io_write_all(io, handle, dict->user_pool + e->surf_off,
                         e->surf_len) != 0 ||
            io_write_all(io, handle, "\t", 1) != 0 ||
            io_write_all(io, handle, label, (long)strlen(label)) != 0 ||
            io_write_all(io, handle, "\n", 1) != 0) {
            io->close(handle);
            return -1;
        }
    }
    io->close(handle);
    dict->user_dirty = 0;
    return dict->user_count;
}

/* 位置 pos で読みが完全一致するユーザー単語をラティスへ注入する。
 * 候補剪定の対象外とし、低コストで第1候補を狙う。次候補リスト
 * にも通常ノードとして現れる。動詞も活用生成はしない。 */
static void inject_user_words(KkcDict *dict, KkcWorkspace *ws,
                              const uint8_t *input, int pos, int rem) {
    for (int i = 0; i < dict->user_count; i++) {
        const KkcUserEntry *e = &dict->user[i];
        if (e->yomi_len > rem) continue;
        if (memcmp(dict->user_pool + e->yomi_off, input + pos,
                   e->yomi_len) != 0) {
            continue;
        }
        if (ws->scan_target_end >= 0 &&
            pos + e->yomi_len != ws->scan_target_end) {
            continue;
        }
        const uint8_t *surf =
            (const uint8_t *)(dict->user_pool + e->surf_off);
        const uint8_t *surf_arg = surf;
        if (e->surf_len == e->yomi_len &&
            memcmp(surf, input + pos, e->surf_len) == 0) {
            surf_arg = NULL;  /* 表記=読み: 入力参照でプール節約 */
        }
        int bonus = learn_bonus(dict, input + pos, e->yomi_len,
                                surf, e->surf_len);
        uint8_t cluster = user_cluster(dict, e->pos);
        add_lattice_node(ws, (uint8_t)pos,
                         (uint8_t)(pos + e->yomi_len),
                         cluster, cluster,
                         (int16_t)(KKC_USER_WORD_COST - bonus),
                         surf_arg, e->surf_len);
    }
}

/*
 * レコード列の走査 (メモリ上 / ディスク上の共通判定)。
 * 戻り値: 1 = 走査打ち切り (早期打ち切り or 候補上限), 0 = 継続
 */
/* 一致時の処理だけ分離し、不一致判定を走査ループへ展開する */
static int scan_match_record(KkcDict *dict, KkcWorkspace *ws,
                             const uint8_t *input, int pos,
                             const uint8_t *ptr, int allow_break)
    __attribute__((noinline));
static int scan_match_record(KkcDict *dict, KkcWorkspace *ws,
                             const uint8_t *input, int pos,
                             const uint8_t *ptr, int allow_break) {
    uint8_t ylen = ptr[0];
    uint8_t slen = ptr[1];
    uint8_t lid  = ptr[2];
    uint8_t rid  = ptr[3];
    int16_t cost = read_be16s(ptr + 4);
    const uint8_t *yomi_ptr = ptr + 6;
    const uint8_t *surf_ptr = yomi_ptr + ylen;
    if (ws->scan_target_end >= 0 && pos + ylen != ws->scan_target_end) {
        return 0;
    }
    if (ws->scan_target_end >= 0 &&
        ws->pos_candidates >= KKC_RESIZE_MAX_CANDIDATES) {
        return 1;
    }
#if KKC_MAX_CANDIDATES_PER_POS > 0
    if (ws->scan_target_end < 0 && allow_break != 2 &&
        ws->pos_candidates >= KKC_MAX_CANDIDATES_PER_POS) {
        return 1;
    }
#endif
    if (ws->node_used >= ws->node_limit) {
        /* 満杯: 以降の走査・読み込みは無駄なので打ち切る
         * (単パス時は2パス作り直しの合図にもなる) */
        ws->node_overflow = 1;
        return 1;
    }
    if (ws->scan_pass == 1 && ws->scan_target_end < 0) {
        /* 2パス1巡目: 同一スパン上限までで全位置を確保する */
        if (ws->span_count[ylen] >= KKC_PER_SPAN_CAP)
            return 0;
        ws->span_count[ylen]++;
    } else if (ws->scan_pass == 2 && ws->scan_target_end < 0) {
        /* 2パス2巡目: 1巡目で登録済みの同一ノードは重複登録しない */
        uint16_t ni;
        for (ni = ws->pass1_heads[pos];
             ni != KKC_NODE_NONE;
             ni = ws->node_pool[ni].next_idx) {
            const LatticeNode *en = &ws->node_pool[ni];
            if (en->pad != 1 ||
                en->end_pos != pos + ylen ||
                en->left_id != lid ||
                en->right_id != rid ||
                en->surf_len != slen)
                continue;
            if (en->surf_off == KKC_SURF_INPUT) {
                if (slen == ylen &&
                    memcmp(surf_ptr, yomi_ptr, slen) == 0)
                    return 0;
            } else if (memcmp(ws->surface_pool + en->surf_off,
                              surf_ptr, slen) == 0) {
                return 0;
            }
        }
    }
    ws->pos_candidates++;
    if (allow_break == 2) ws->chunk_candidates++;
    const uint8_t *surf_arg = surf_ptr;
    if (slen == ylen && memcmp(surf_ptr, yomi_ptr, slen) == 0) {
        surf_arg = NULL;  /* 表記=読み: 入力参照でプール節約 */
    }
    int bonus = learn_bonus(dict, input + pos, ylen, surf_ptr, slen);
    add_lattice_node(ws, (uint8_t)pos, (uint8_t)(pos + ylen),
                     lid, rid, (int16_t)(cost - bonus), surf_arg, slen);
    return 0;
}

static inline int scan_one_record(KkcDict *dict, KkcWorkspace *ws, const uint8_t *input, int pos, int rem,
                           const uint8_t *ptr, int allow_break, uint32_t key4, uint16_t key2)
    __attribute__((always_inline));
static inline int scan_one_record(KkcDict *dict, KkcWorkspace *ws, const uint8_t *input, int pos, int rem,
                           const uint8_t *ptr, int allow_break, uint32_t key4, uint16_t key2) {
    uint8_t ylen = ptr[0];
    const uint8_t *yomi_ptr = ptr + 6;
    int gcmp = -1;
    if (allow_break == 2) {
        /* v3 チャンク列: 読み先頭6バイトのグループ内コスト昇順 */
        if (ylen >= 6 && rem >= 6) {
            uint32_t h = read_be32(yomi_ptr);
            if (h < key4) return 0;  /* 対象グループ前: 一致しえない */
            if (h > key4) return 1;
            {
                uint16_t h2 = read_be16(yomi_ptr + 4);
                if (h2 < key2) return 0;
                if (h2 > key2) return 1;
            }
            gcmp = 0;
        } else {
            gcmp = memcmp(yomi_ptr, input + pos, 6);
            if (gcmp > 0) return 1;
            if (gcmp < 0 && ylen >= 6) return 0;
        }
        if (gcmp == 0 && ws->scan_target_end < 0) {
#if KKC_CANDIDATE_COST_CEILING > 0
            if (read_be16s(ptr + 4) > KKC_CANDIDATE_COST_CEILING) return 1;
#endif
#if KKC_MAX_CANDIDATES_PER_POS > 0
            if (ws->chunk_candidates >= KKC_MAX_CANDIDATES_PER_POS) return 1;
#endif
        }
        if (gcmp == 0 && ws->scan_target_end >= 0 &&
            ws->pos_candidates >= KKC_RESIZE_MAX_CANDIDATES) {
            return 1;
        }
    }
    if (ylen <= rem) {
        int cmp;
        if (allow_break == 2 && gcmp == 0)
            cmp = (ylen == 6 ||
                   memcmp(yomi_ptr + 6, input + pos + 6, ylen - 6) == 0)
                  ? 0 : -1;
        else
            cmp = memcmp(yomi_ptr, input + pos, ylen);
        if (cmp == 0) {
            return scan_match_record(dict, ws, input, pos, ptr,
                                     allow_break);
        } else if (cmp > 0 && allow_break == 1) {
            return 1;
        }
    } else {
        if (allow_break == 1 &&
            memcmp(yomi_ptr, input + pos, (size_t)rem) > 0) {
            return 1;
        }
    }
    return 0;
}

static void scan_record_mem(KkcDict *dict, KkcWorkspace *ws, const uint8_t *input, int pos, int rem,
                            const uint8_t *ptr, uint32_t length, int allow_break) {
    const uint8_t *end = ptr + length;
    uint32_t key4 = 0; uint16_t key2 = 0;
    if (rem >= 6) {
        const uint8_t *k = input + pos;
        key4 = ((uint32_t)k[0] << 24) | ((uint32_t)k[1] << 16) |
               ((uint32_t)k[2] << 8) | k[3];
        key2 = (uint16_t)(((uint16_t)k[4] << 8) | k[5]);
    }
    while (ptr + 6 <= end) {
        uint16_t rec_size = (uint16_t)((6U + ptr[0] + ptr[1] + 1U) & ~1U);
        if (ptr + rec_size > end) break;
        if (scan_one_record(dict, ws, input, pos, rem, ptr, allow_break, key4, key2)) break;
        ptr += rec_size;
    }
}

/*
 * バケット内レコード範囲を作業バッファへチャンク読みしながら走査する。
 * 辞書順の早期打ち切りに達したら残りは読まない。
 * チャンク境界で分断されたレコードは先頭へ寄せて次チャンクと繋ぐ。
 */
static void scan_record_range(KkcDict *dict, KkcWorkspace *ws,
                              const uint8_t *input, int pos, int rem,
                              uint32_t abs_offset, uint32_t length,
                              int allow_break) {
    uint32_t cur_offset = abs_offset;
    uint32_t remaining = length;
    uint32_t key4 = 0; uint16_t key2 = 0;
    if (rem >= 6) {
        const uint8_t *k = input + pos;
        key4 = ((uint32_t)k[0] << 24) | ((uint32_t)k[1] << 16) |
               ((uint32_t)k[2] << 8) | k[3];
        key2 = (uint16_t)(((uint16_t)k[4] << 8) | k[5]);
    }
    size_t carry = 0;
    int scan_done = 0;

    while (!scan_done && remaining > 0) {
        size_t want = KKC_WORK_BUF_SIZE - carry;
        if (want > KKC_READ_CHUNK) want = KKC_READ_CHUNK;
        if (want > remaining) want = remaining;
        size_t read_bytes = dict_read_direct(dict, cur_offset,
                                             dict->work_buf + carry, want);
        if (read_bytes == 0) break;
        cur_offset += (uint32_t)read_bytes;
        remaining -= (uint32_t)read_bytes;

        const uint8_t *ptr = dict->work_buf;
        const uint8_t *end = dict->work_buf + carry + read_bytes;
        carry = 0;

        while (ptr + 6 <= end) {
            uint16_t rec_size = (uint16_t)((6U + ptr[0] + ptr[1] + 1U) & ~1U);
            if (ptr + rec_size > end) break;  /* チャンク境界で分断 */
            if (scan_one_record(dict, ws, input, pos, rem, ptr, allow_break, key4, key2)) {
                scan_done = 1;
                break;
            }
            ptr += rec_size;
        }

        if (!scan_done && remaining > 0 && ptr < end) {
            carry = (size_t)(end - ptr);
            if (carry >= KKC_WORK_BUF_SIZE) break;  /* 壊れた辞書 */
            memmove(dict->work_buf, ptr, carry);
        }
    }
}

/*
 * バケット走査。v2 辞書で skip_threshold を超えるバケットには
 * スキップ索引が付いている:
 *   [skip_count u16][head_len u16]
 *   [索引エントリ x skip_count: chunk_offset u32, 先頭読み8バイト]
 *   [先頭セクション: 読み5バイト以下の短い単語]
 *   [チャンク列: 残りの単語 (読み6バイト以上)]
 * 短い単語は常時走査し、チャンク列は索引で開始位置まで飛ばす。
 * キー比較は先頭6バイトで行う: 一致しうる読みは入力の接頭辞で
 * 長さ6以上だから、キー6バイトが入力6バイトより小さい最後の
 * チャンクから走査すれば取りこぼしがない (5バイト比較では
 * SJISかなの先行バイトが揃って判別できない)。
 */
static void scan_bucket(KkcDict *dict, KkcWorkspace *ws,
                        const uint8_t *input, int pos, int rem,
                        const BucketIndex *bkt, uint32_t bkt_length) {
    if (dict->skip_threshold == 0 || bkt_length <= dict->skip_threshold) {
        /* 索引なしバケット: 作業バッファに収まれば全体をキャッシュ対象にする */
        if (bkt_length <= KKC_READ_CHUNK) {  /* 1チャンクで読める小バケットのみ全体キャッシュ */
#if KKC_CACHE_SIZE > 0
            uint16_t cached_len = 0;
            const uint8_t *cached = cache_get(dict, bkt->offset, &cached_len);
            if (cached != NULL && cached_len == bkt_length) {
                scan_record_mem(dict, ws, input, pos, rem, cached, bkt_length, 1);
                return;
            }
#endif
            if (dict_read_direct(dict, bkt->offset, dict->work_buf,
                                 bkt_length) == bkt_length) {
#if KKC_CACHE_SIZE > 0
                cache_put(dict, bkt->offset, dict->work_buf,
                          (uint16_t)bkt_length);
#endif
                scan_record_mem(dict, ws, input, pos, rem, dict->work_buf,
                                bkt_length, 1);
                return;
            }
        }
        scan_record_range(dict, ws, input, pos, rem, bkt->offset, bkt_length, 1);
        return;
    }

    /* 索引付きバケット: ヘッダ+索引+先頭セクションをまとめて扱う */
    const uint8_t *blob = NULL;
    uint16_t blob_len = 0;
#if KKC_CACHE_SIZE > 0
    blob = cache_get(dict, bkt->offset, &blob_len);
#endif
    if (blob == NULL) {
        uint8_t hdr4[4];
        if (dict_read_direct(dict, bkt->offset, hdr4, 4) != 4) return;
        uint16_t skip_count = read_be16(hdr4);
        uint16_t head_len   = read_be16(hdr4 + 2);
        uint32_t want_len = 4U + (uint32_t)skip_count * 12U + head_len;
        if (want_len > bkt_length || want_len > KKC_WORK_BUF_SIZE) {
            /* 索引が作業バッファに収まらない等: 索引を無視して全走査。
             * 伸縮再走査では対象範囲が入り得ないセクションは読まない
             * (先頭=読み5バイト以下 / チャンク列=読み6バイト以上)。 */
            uint32_t head_rel = 4U + (uint32_t)skip_count * 12U;
            int target_len = (ws->scan_target_end >= 0) ?
                ws->scan_target_end - pos : -1;
            if (head_len > 0 && head_rel + head_len <= bkt_length &&
                target_len <= 5) {
                scan_record_range(dict, ws, input, pos, rem,
                                  bkt->offset + head_rel, head_len, 0);
            }
            if (head_rel + head_len < bkt_length && target_len != 0 &&
                (target_len < 0 || target_len >= 6)) {
                scan_record_range(dict, ws, input, pos, rem,
                                  bkt->offset + head_rel + head_len,
                                  bkt_length - head_rel - head_len, 1);
            }
            return;
        }
        memcpy(dict->work_buf, hdr4, 4);
        if (want_len > 4 &&
            dict_read_direct(dict, bkt->offset + 4, dict->work_buf + 4,
                             want_len - 4) != want_len - 4) {
            return;
        }
        blob = dict->work_buf;
        blob_len = (uint16_t)want_len;
#if KKC_CACHE_SIZE > 0
        cache_put(dict, bkt->offset, blob, blob_len);
        /* cache_put 後も blob (work_buf) は有効。次回以降はキャッシュから引く */
#endif
    }

    uint16_t skip_count = read_be16(blob);
    uint16_t head_len   = read_be16(blob + 2);
    uint32_t entries_bytes = (uint32_t)skip_count * 12U;
    uint32_t head_rel = 4U + entries_bytes;
    if (head_rel + head_len != blob_len) return;  /* 壊れた辞書 */

    /*
     * 開始チャンク決定。キー比較長は6バイト (索引エントリのキーは
     * 8バイト保持だが、グループ化・比較の基準は先頭6バイト。
     * head は読み5バイト以下、chunk は6バイト以上)。
     * rem が比較長未満なら長読み単語は一致しえないので
     * 先頭セクションのみ走査する。
     */
    int cmp_len = 6;
    uint32_t start_rel = bkt_length;
    if (rem >= cmp_len && skip_count > 0) {
        int lo = 0, hi = skip_count;  /* key < 入力 の個数 */
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            const uint8_t *key = blob + 4 + mid * 12 + 4;
            if (memcmp(key, input + pos, (size_t)cmp_len) < 0) lo = mid + 1;
            else hi = mid;
        }
        int idx = (lo > 0) ? lo - 1 : 0;
        start_rel = read_be32(blob + 4 + idx * 12);
        if (start_rel < head_rel + head_len || start_rel >= bkt_length) {
            start_rel = head_rel + head_len;  /* 壊れた索引への防御 */
        }
    } else if (rem >= cmp_len) {
        start_rel = head_rel + head_len;
    }

    /* 伸縮再走査では対象範囲が入り得ないセクションを走査しない。
     * 特に対象が短い読み (5バイト以下) のときチャンク列を読むと、
     * 先頭6バイトが一致するグループ全体 (数十KB) を無駄に読む。 */
    int target_len = (ws->scan_target_end >= 0) ?
        ws->scan_target_end - pos : -1;
    if (head_len > 0 && target_len <= 5) {
        scan_record_mem(dict, ws, input, pos, rem, blob + head_rel, head_len, 0);
    }
    ws->chunk_candidates = 0;
    if (start_rel < bkt_length &&
        (target_len < 0 || target_len >= 6)) {
        /* v3 はコスト順チャンク列 (打ち切り方式2)、v2 は読み順 (方式1) */
        scan_record_range(dict, ws, input, pos, rem,
                          bkt->offset + start_rel, bkt_length - start_rel,
                          (dict->version >= 3) ? 2 : 1);
    }
}


/* =========================================================
 * 文節区切り学習の変換時適用
 * build_lattice 冒頭で入力に一致する境界スパンを事前計算し
 * (位置 x 表128件の照合はここだけ)、各位置では一致スパンに
 * ついて剪定なし再走査・合成/直接ノード注入を行い、ビーム
 * サーチでは一致スパンと完全一致するノードからボーナスを引く。
 * ========================================================= */
static void boundary_precompute(KkcDict *dict, KkcWorkspace *ws,
                                const uint8_t *input, int in_len) {
    ws->boundary_match_count = 0;
    for (int pos = 0; pos < in_len; ) {
        int step = 0;
        extract_sjis_char(input + pos, in_len - pos, &step);
        for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
            const KkcBoundaryEntry *e = &dict->boundary[i];
            int end;
            if (e->yomi_len == 0) continue;
            end = pos + e->yomi_len;
            if (end > in_len) continue;
            if (memcmp(e->yomi, input + pos, e->yomi_len) != 0)
                continue;
            if (e->next_len > 0) {
                if (end + e->next_len > in_len ||
                    memcmp(e->next, input + end, e->next_len) != 0)
                    continue;
            } else if (end != in_len) {
                continue;  /* 次先頭なしは文末スパン専用 */
            }
            if (ws->boundary_match_count >= KKC_BOUNDARY_MATCH_MAX)
                return;
            KkcBoundaryMatch *m =
                &ws->boundary_match[ws->boundary_match_count++];
            m->start_pos = (uint8_t)pos;
            m->end_pos = (uint8_t)end;
            m->bonus = e->bonus;
            m->entry_idx = (int16_t)i;
            m->pad = 0;
        }
        pos += step;
    }
}

static const char *boundary_node_surface(const KkcWorkspace *ws,
                                         const LatticeNode *n) {
    return (n->surf_off == KKC_SURF_INPUT)
        ? ws->input_buf + n->start_pos
        : ws->surface_pool + n->surf_off;
}

/* 位置 pos で始まる一致スパンについて、ラティスにそのスパンが
 * 取れるよう手当てする:
 *  - 完全一致ノードが剪定で無い場合は剪定なし再走査
 *    (首都・昨日型)。既にある場合は再走査しない
 *    (読み込み量とノード増加による後続文節の崩れを抑える)
 *  - 学習表記のノードが無い場合は表記を直接注入
 *    (辞書に無いスパン あめなので型、表記が再走査上限外の
 *     よんで->読んで型)。品詞は完全一致/頭部ノードから借り、
 *     無ければ名詞クラスタ。単語学習ボーナスも適用する
 *  - 表記が無い境界 (旧形式等) で完全一致も無い場合は
 *    頭部変換+残りかなの合成ノード (伸縮時と同方式) */
static void inject_boundary_nodes(KkcDict *dict, KkcWorkspace *ws,
                                  const uint8_t *input, int in_len,
                                  int pos) {
    for (int mi = 0; mi < ws->boundary_match_count; mi++) {
        const KkcBoundaryMatch *m = &ws->boundary_match[mi];
        const KkcBoundaryEntry *e;
        int end, has_exact = 0, has_surf = 0;
        if (m->start_pos != pos) continue;
        e = &dict->boundary[m->entry_idx];
        end = m->end_pos;
        for (uint16_t ni = ws->pos_heads[pos]; ni != KKC_NODE_NONE;
             ni = ws->node_pool[ni].next_idx) {
            const LatticeNode *n = &ws->node_pool[ni];
            if (n->end_pos != end) continue;
            has_exact = 1;
            if (e->surf_len > 0 && n->surf_len == e->surf_len &&
                memcmp(boundary_node_surface(ws, n), e->surf,
                       e->surf_len) == 0) {
                has_surf = 1;
            }
        }
        if (!has_exact) {
            int rem = in_len - pos;
            uint32_t key32 = make_search_key32(input + pos, rem);
            const BucketIndex *bkt = find_bucket_2level(dict, key32);
            if (bkt != NULL) {
                ws->scan_target_end = (int16_t)end;
                ws->pos_candidates = 0;
                scan_bucket(dict, ws, input, pos, rem, bkt,
                            bucket_length(dict, bkt));
                ws->scan_target_end = -1;
            }
            for (uint16_t ni = ws->pos_heads[pos];
                 ni != KKC_NODE_NONE;
                 ni = ws->node_pool[ni].next_idx) {
                const LatticeNode *n = &ws->node_pool[ni];
                if (n->end_pos != end) continue;
                has_exact = 1;
                if (e->surf_len > 0 &&
                    n->surf_len == e->surf_len &&
                    memcmp(boundary_node_surface(ws, n), e->surf,
                           e->surf_len) == 0) {
                    has_surf = 1;
                }
            }
        }
        if (has_surf) continue;
        if (e->surf_len > 0) {
            /* 学習表記の直接注入 */
            uint8_t lid = 0, rid = 0;
            int32_t best = 0x7FFFFFFFL;
            int head_end = pos;
            for (uint16_t ni = ws->pos_heads[pos];
                 ni != KKC_NODE_NONE;
                 ni = ws->node_pool[ni].next_idx) {
                const LatticeNode *n = &ws->node_pool[ni];
                if (n->end_pos == end && n->word_cost < best) {
                    best = n->word_cost;
                    lid = n->left_id;
                    rid = n->right_id;
                }
                if (n->end_pos > head_end && n->end_pos < end)
                    head_end = n->end_pos;
            }
            if (best == 0x7FFFFFFFL && head_end > pos) {
                best = 0x7FFFFFFFL;
                for (uint16_t ni = ws->pos_heads[pos];
                     ni != KKC_NODE_NONE;
                     ni = ws->node_pool[ni].next_idx) {
                    const LatticeNode *n = &ws->node_pool[ni];
                    if (n->end_pos == head_end &&
                        n->word_cost < best) {
                        best = n->word_cost;
                        lid = n->left_id;
                        rid = n->right_id;
                    }
                }
            }
            if (best == 0x7FFFFFFFL) {
                lid = rid = user_cluster(dict, KKC_USER_POS_NOUN);
            }
            {
                int wb = learn_bonus(dict, input + pos, end - pos,
                                     (const uint8_t *)e->surf,
                                     e->surf_len);
                const uint8_t *surf_arg =
                    (const uint8_t *)e->surf;
                if (e->surf_len == end - pos &&
                    memcmp(e->surf, input + pos,
                           e->surf_len) == 0) {
                    surf_arg = NULL;  /* 表記=読み */
                }
                add_lattice_node(ws, (uint8_t)pos, (uint8_t)end,
                                 lid, rid,
                                 (int16_t)(1000 - wb), surf_arg,
                                 e->surf_len);
            }
            continue;
        }
        if (has_exact) continue;
        /* 表記なし境界: 頭部変換+残りかなの合成ノード */
        {
            int head_end = pos;
            uint16_t heads[64];
            int nheads = 0;
            for (uint16_t ni = ws->pos_heads[pos];
                 ni != KKC_NODE_NONE;
                 ni = ws->node_pool[ni].next_idx) {
                const LatticeNode *n = &ws->node_pool[ni];
                if (n->end_pos > head_end && n->end_pos < end)
                    head_end = n->end_pos;
            }
            if (head_end <= pos) continue;
            for (uint16_t ni = ws->pos_heads[pos];
                 ni != KKC_NODE_NONE && nheads < 64;
                 ni = ws->node_pool[ni].next_idx) {
                if (ws->node_pool[ni].end_pos == head_end)
                    heads[nheads++] = ni;
            }
            for (int hi = 0; hi < nheads; hi++) {
                const LatticeNode *hd = &ws->node_pool[heads[hi]];
                char surf[KKC_MAX_INPUT_BYTES + 1];
                int slen = hd->surf_len;
                int suffix = end - head_end;
                const char *hs;
                int wb;
                if (slen + suffix > KKC_MAX_INPUT_BYTES) continue;
                hs = boundary_node_surface(ws, hd);
                memcpy(surf, hs, (size_t)slen);
                memcpy(surf + slen, input + head_end,
                       (size_t)suffix);
                wb = learn_bonus(dict, input + pos, end - pos,
                                 (const uint8_t *)surf,
                                 slen + suffix);
                add_lattice_node(ws, (uint8_t)pos, (uint8_t)end,
                                 hd->left_id, hd->right_id,
                                 (int16_t)(hd->word_cost + 1000 - wb),
                                 (const uint8_t *)surf,
                                 (uint8_t)(slen + suffix));
            }
        }
    }
}

/*
 * ラティス構築本体。two_pass=0 は従来の単パス、two_pass=1 は
 * 長文用2パス (1巡目: 同一スパン上限付きで全位置確保、
 * 2巡目: 残り充填)。ユーザー辞書・境界学習の注入は単パス
 * または1巡目のみ行う (2巡目で再注入すると重複するため。
 * 境界注入の剪定なし再走査も1巡目で済ませる)。
 * 構築中は伸縮用予約を引いたノード上限を使い、単パスで上限に
 * 達した場合は node_overflow が立つ。
 */
static void build_lattice_once(KkcDict *dict, KkcWorkspace *ws,
                               const uint8_t *input, int in_len,
                               int two_pass) {
    ws->scan_target_end = -1;
    ws->node_used = 0;
    ws->surface_used = 0;
    ws->node_overflow = 0;
    ws->node_limit = (KKC_MAX_LATTICE_NODES > KKC_RESIZE_NODE_RESERVE)
        ? (uint16_t)(KKC_MAX_LATTICE_NODES - KKC_RESIZE_NODE_RESERVE)
        : (uint16_t)KKC_MAX_LATTICE_NODES;
    ws->scan_pass = two_pass ? 1 : 0;
    memset(ws->pos_heads, 0xFF, sizeof(ws->pos_heads));  /* KKC_NODE_NONE */

    /*
     * 1. 未登録語フォールバックの1文字パスを先に全位置分確保する。
     * ノードプールが枯渇しても行き止まりにならないため。
     * 候補は後から各位置リストの先頭へ積まれるので、走査順は変わらない。
     */
    for (int pos = 0; pos < in_len; ) {
        int char_step = 0;
        extract_sjis_char(input + pos, in_len - pos, &char_step);
        add_lattice_node(ws, (uint8_t)pos, (uint8_t)(pos + char_step),
                         POS_BOS_EOS, POS_BOS_EOS, UNKNOWN_WORD_COST,
                         NULL, (uint8_t)char_step);
        pos += char_step;
    }

    for (int pass = two_pass ? 1 : 0; pass <= (two_pass ? 2 : 0);
         pass++) {
        int pos = 0;
        ws->scan_pass = (uint8_t)pass;
        while (pos < in_len) {
            int rem = in_len - pos;
            int char_step = 0;
            extract_sjis_char(input + pos, rem, &char_step);

            /* 2. バケット検索 & ディスク読み込み */
            uint32_t key32 = make_search_key32(input + pos, rem);
            const BucketIndex *bkt = find_bucket_2level(dict, key32);

            ws->pos_candidates = 0;
            if (pass == 1) {
                memset(ws->span_count, 0, sizeof(ws->span_count));
                /* フォールバック分を1文字スパンに数える */
                if (char_step <= KKC_MAX_INPUT_BYTES)
                    ws->span_count[char_step] = 1;
            }
            uint32_t bkt_length =
                (bkt != NULL) ? bucket_length(dict, bkt) : 0;
            if (bkt != NULL && bkt_length > 0) {
                scan_bucket(dict, ws, input, pos, rem, bkt,
                            bkt_length);
            }
            if (pass != 2) {
                /* 3. ユーザー辞書の注入 (剪定対象外) */
                if (dict->user_count > 0) {
                    inject_user_words(dict, ws, input, pos, rem);
                }
                /* 4. 文節区切り学習スパンの手当て */
                if (ws->boundary_match_count > 0) {
                    inject_boundary_nodes(dict, ws, input, in_len,
                                          pos);
                }
            }

            if (pass == 1) {
                ws->pass1_heads[pos] = ws->pos_heads[pos];
            }
            pos += char_step;
            /* 満杯になったら残り位置の走査は読み込みを
             * 増やすだけなので打ち切る (単パス時は2パス
             * 作り直し、2巡目時は充填完了、1巡目時は
             * 2巡目も不要) */
            if (ws->node_used >= ws->node_limit) {
                if (pos < in_len) ws->node_overflow = 1;
                break;
            }
        }
        /* 1巡目でほぼ満杯なら2巡目は読み込みを増やすだけ */
        if (pass == 1 &&
            ws->node_used + 16 >= ws->node_limit) {
            break;
        }
    }
    ws->scan_pass = 0;
    /* 伸縮時は予約分も使えるよう上限を戻す */
    ws->node_limit = (uint16_t)KKC_MAX_LATTICE_NODES;
}

static void build_lattice(KkcDict *dict, KkcWorkspace *ws, const uint8_t *input, int in_len) {
    boundary_precompute(dict, ws, input, in_len);
    if (in_len > KKC_TWO_PASS_MIN_BYTES) {
        /* 長文は最初から2パス (単パス試行の読み込みを避ける) */
        build_lattice_once(dict, ws, input, in_len, 1);
        return;
    }
    build_lattice_once(dict, ws, input, in_len, 0);
    if (ws->node_overflow) {
        /* 候補の多い中長文: 後半が1文字化する前に
         * 2パス配分で作り直す */
        build_lattice_once(dict, ws, input, in_len, 1);
    }
}

/*
 * m68k_kkc.c (Part 3/3)
 */

/* =========================================================
 * ビームサーチ (幅制限付き Viterbi 探索)
 * ========================================================= */
static void insert_beam_candidate(KkcWorkspace *ws, int end_pos, int32_t score,
                                  uint16_t node_idx, uint8_t prev_idx, uint8_t right_id) {
    BeamState *arr = ws->beam[end_pos];
    uint8_t count = ws->beam_count[end_pos];

    /* ビームが満杯かつ最悪スコア以上なら即枝切り */
    if (count >= KKC_BEAM_WIDTH && score >= arr[count - 1].total_score) {
        return;
    }

    /* 挿入位置探索 (スコア昇順維持) */
    int insert_idx = (count < KKC_BEAM_WIDTH) ? count : (KKC_BEAM_WIDTH - 1);
    while (insert_idx > 0 && score < arr[insert_idx - 1].total_score) {
        if (insert_idx < KKC_BEAM_WIDTH) {
            arr[insert_idx] = arr[insert_idx - 1];
        }
        insert_idx--;
    }

    arr[insert_idx].total_score = score;
    arr[insert_idx].node_idx    = node_idx;
    arr[insert_idx].prev_idx    = prev_idx;
    arr[insert_idx].right_id    = right_id;

    if (count < KKC_BEAM_WIDTH) {
        ws->beam_count[end_pos] = count + 1;
    }
}

/* from_pos から文末までビームサーチし、最良パスのノード列を
 * trace_idx (逆順) に入れる。戻り値はスコア、失敗時 -1。 */
static int beam_search(KkcDict *dict, KkcWorkspace *ws, int in_len,
                       int from_pos, uint8_t init_rid,
                       uint16_t *trace_idx, int *trace_len_out) {
    for (int i = from_pos; i <= in_len; i++) ws->beam_count[i] = 0;
    ws->beam[from_pos][0].total_score = 0;
    ws->beam[from_pos][0].node_idx    = KKC_NODE_NONE;
    ws->beam[from_pos][0].prev_idx    = 0;
    ws->beam[from_pos][0].right_id    = init_rid;
    ws->beam_count[from_pos]          = 1;

    for (int pos = from_pos; pos < in_len; pos++) {
        uint8_t b_cnt = ws->beam_count[pos];
        if (b_cnt == 0) continue;
        BeamState *cur_beams = ws->beam[pos];
        /* この位置で始まる境界学習スパン (通常0〜数件) */
        const KkcBoundaryMatch *bmatch[8];
        int nbmatch = 0;
        for (int mi = 0; mi < ws->boundary_match_count &&
             nbmatch < 8; mi++) {
            if (ws->boundary_match[mi].start_pos == pos)
                bmatch[nbmatch++] = &ws->boundary_match[mi];
        }
        for (uint16_t node_idx = ws->pos_heads[pos];
             node_idx != KKC_NODE_NONE;
             node_idx = ws->node_pool[node_idx].next_idx) {
            const LatticeNode *node = &ws->node_pool[node_idx];
            int bb = 0;
            for (int mi = 0; mi < nbmatch; mi++) {
                if (bmatch[mi]->end_pos == node->end_pos &&
                    bmatch[mi]->bonus > bb) {
                    bb = bmatch[mi]->bonus;
                }
            }
            for (uint8_t b = 0; b < b_cnt; b++) {
                int16_t c_cost = get_conn_cost(dict, cur_beams[b].right_id,
                                               node->left_id);
                int32_t new_score = cur_beams[b].total_score +
                                    (int32_t)c_cost + node->word_cost - bb;
                insert_beam_candidate(ws, node->end_pos, new_score,
                                      node_idx, b, node->right_id);
            }
        }
    }

    uint8_t final_cnt = ws->beam_count[in_len];
    if (final_cnt == 0) return -1;
    BeamState *best_state = NULL;
    int32_t best_final_score = 0x7FFFFFFFL;
    for (uint8_t b = 0; b < final_cnt; b++) {
        BeamState *bs = &ws->beam[in_len][b];
        int32_t total = bs->total_score +
                        get_conn_cost(dict, bs->right_id, POS_BOS_EOS);
        if (total < best_final_score) {
            best_final_score = total;
            best_state = bs;
        }
    }
    int trace_len = 0;
    const BeamState *cur = best_state;
    while (cur->node_idx != KKC_NODE_NONE) {
        const LatticeNode *n = &ws->node_pool[cur->node_idx];
        trace_idx[trace_len++] = cur->node_idx;
        cur = &ws->beam[n->start_pos][cur->prev_idx];
    }
    *trace_len_out = trace_len;
    return (int)best_final_score;
}

static int kkc_convert(KkcDict *dict, KkcWorkspace *ws, const char *yomi_sjis,
                char *out_buf, size_t out_buf_size) {
    int in_len = (int)strlen(yomi_sjis);
    if (in_len <= 0 || in_len > KKC_MAX_INPUT_BYTES) {
        if (out_buf_size > 0) out_buf[0] = '\0';
        return -1;
    }

    dict->stat_read_bytes = 0;
    dict->stat_seeks = 0;
    ws->segment_count = 0;
    ws->cand_gen++;  /* 候補リストキャッシュ無効化 */
    memcpy(ws->input_buf, yomi_sjis, (size_t)in_len + 1);

    build_lattice(dict, ws, (const uint8_t *)yomi_sjis, in_len);

    uint16_t trace[KKC_MAX_INPUT_BYTES];
    int trace_len = 0;
    int score = beam_search(dict, ws, in_len, 0, POS_BOS_EOS,
                            trace, &trace_len);
    if (trace_len == 0) {  /* スコアはユーザー単語で負にもなる */
        if (out_buf_size > 0) out_buf[0] = '\0';
        return -2;
    }

    /* 文節情報を保存 (次候補リスト用) */
    ws->segment_count = 0;
    for (int i = trace_len - 1; i >= 0 && ws->segment_count < KKC_MAX_SEGMENTS; i--) {
        const LatticeNode *n = &ws->node_pool[trace[i]];
        KkcSegment *seg = &ws->segments[ws->segment_count++];
        seg->start_pos = n->start_pos;
        seg->end_pos   = n->end_pos;
        seg->node_idx  = trace[i];
        seg->resized   = 0;
    }

    size_t out_pos = 0;
    for (int i = trace_len - 1; i >= 0; i--) {
        const LatticeNode *n = &ws->node_pool[trace[i]];
        if (out_pos + n->surf_len >= out_buf_size) break;
        const char *surf = (n->surf_off == KKC_SURF_INPUT)
            ? yomi_sjis + n->start_pos
            : ws->surface_pool + n->surf_off;
        memcpy(out_buf + out_pos, surf, n->surf_len);
        out_pos += n->surf_len;
    }
    out_buf[out_pos] = '\0';
    return score < 0 ? 0 : score;
}

/* =========================================================
 * 次候補リスト API (anthy_get_segment 相当)
 * kkc_convert の直後に呼ぶこと。候補順は
 *   第1候補 (選択ノード) -> 同一読み範囲の辞書候補 (単語コスト順、
 *   表記重複除去) -> 特殊候補 (ひらがな / カタカナ)
 * 追加の辞書読み込みは行わない。
 * ========================================================= */
static void to_katakana(char *buf, const char *reading, int rlen) {
    memcpy(buf, reading, (size_t)rlen);
    for (int i = 0; i + 1 < rlen; i += 2) {
        uint8_t b1 = (uint8_t)buf[i], b2 = (uint8_t)buf[i + 1];
        if (b1 == 0x82 && b2 >= 0x9F && b2 <= 0xF1) {
            int k = b2 - 0x9F;
            buf[i] = (char)0x83;
            buf[i + 1] = (char)(k < 63 ? 0x40 + k : 0x41 + k);
        }
    }
}

static const char *node_surface(const KkcWorkspace *ws, const LatticeNode *n) {
    return (n->surf_off == KKC_SURF_INPUT)
        ? ws->input_buf + n->start_pos
        : ws->surface_pool + n->surf_off;
}

static int kkc_segment_count(const KkcWorkspace *ws) {
    return ws->segment_count;
}

/* 文節の読み範囲 (バイト位置) を返す。範囲外は -1 */
static int kkc_segment_range(const KkcWorkspace *ws, int seg_idx,
                      int *start_pos, int *end_pos) {
    if (seg_idx < 0 || seg_idx >= ws->segment_count) return -1;
    *start_pos = ws->segments[seg_idx].start_pos;
    *end_pos   = ws->segments[seg_idx].end_pos;
    return 0;
}

/* 候補ノード列を構築する。戻り値は候補数。
 * idx_out にはノードインデックス、特殊候補は KKC_NODE_NONE (ひらがな) /
 * KKC_NODE_NONE-1 (カタカナ) を入れる。 */
static int build_candidate_list_uncached(const KkcWorkspace *ws, int seg_idx,
                                uint16_t *idx_out, int max_out) {
    if (seg_idx < 0 || seg_idx >= ws->segment_count) return 0;
    const KkcSegment *seg = &ws->segments[seg_idx];
    int count = 0;
    if (max_out <= 0) return 0;
    idx_out[count++] = seg->node_idx;

    /* 同一読み範囲の他ノードを単語コスト順に挿入ソート */
    for (uint16_t ni = ws->pos_heads[seg->start_pos];
         ni != KKC_NODE_NONE;
         ni = ws->node_pool[ni].next_idx) {
        const LatticeNode *n = &ws->node_pool[ni];
        if (n->end_pos != seg->end_pos || ni == seg->node_idx) continue;
        /* 表記重複チェック */
        const char *surf = node_surface(ws, n);
        int dup = 0;
        for (int i = 0; i < count; i++) {
            const LatticeNode *m = &ws->node_pool[idx_out[i]];
            if (m->surf_len == n->surf_len &&
                memcmp(node_surface(ws, m), surf, n->surf_len) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;
        if (count >= max_out) {
            /* 上限到達時は最下位より安い場合のみ差し替え */
            if (n->word_cost >= ws->node_pool[idx_out[count - 1]].word_cost) continue;
            count--;
        }
        int ins = count;
        while (ins > 1 && ws->node_pool[idx_out[ins - 1]].word_cost > n->word_cost) {
            idx_out[ins] = idx_out[ins - 1];
            ins--;
        }
        idx_out[ins] = ni;
        count++;
    }

    /* 特殊候補: ひらがな (読みそのまま) / カタカナ */
    if (count < max_out) {
        const char *reading = ws->input_buf + seg->start_pos;
        int rlen = seg->end_pos - seg->start_pos;
        int dup = 0;
        for (int i = 0; i < count; i++) {
            const LatticeNode *m = &ws->node_pool[idx_out[i]];
            if (m->surf_len == rlen &&
                memcmp(node_surface(ws, m), reading, (size_t)rlen) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) idx_out[count++] = KKC_NODE_NONE;
    }
    if (count < max_out) {
        const char *reading = ws->input_buf + seg->start_pos;
        int rlen = seg->end_pos - seg->start_pos;
        char kata[KKC_MAX_INPUT_BYTES + 1];
        to_katakana(kata, reading, rlen);
        int dup = 0;
        for (int i = 0; i < count; i++) {
            if (idx_out[i] == KKC_NODE_NONE) continue;
            const LatticeNode *m = &ws->node_pool[idx_out[i]];
            if (m->surf_len == rlen &&
                memcmp(node_surface(ws, m), kata, (size_t)rlen) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) idx_out[count++] = (uint16_t)(KKC_NODE_NONE - 1);
    }
    return count;
}


/* 候補リスト構築 (キャッシュ付き)。描画側は候補数ぶん
 * get_segment を呼ぶため、再構築を1回に抑える。 */
static int build_candidate_list(KkcWorkspace *ws, int seg_idx,
                                uint16_t *idx_out, int max_out) {
    const KkcSegment *seg;
    int n;
    if (seg_idx < 0 || seg_idx >= ws->segment_count || max_out <= 0)
        return 0;
    seg = &ws->segments[seg_idx];
    if (ws->cand_cache_seg != seg_idx ||
        ws->cand_cache_gen != ws->cand_gen ||
        ws->cand_cache_start != seg->start_pos ||
        ws->cand_cache_end != seg->end_pos ||
        ws->cand_cache_node != seg->node_idx) {
        ws->cand_cache_count = (uint8_t)build_candidate_list_uncached(
            ws, seg_idx, ws->cand_cache, KKC_MAX_CANDIDATES);
        ws->cand_cache_seg = (int16_t)seg_idx;
        ws->cand_cache_gen = ws->cand_gen;
        ws->cand_cache_start = seg->start_pos;
        ws->cand_cache_end = seg->end_pos;
        ws->cand_cache_node = seg->node_idx;
    }
    n = ws->cand_cache_count;
    if (n > max_out) n = max_out;
    memcpy(idx_out, ws->cand_cache, (size_t)n * sizeof(uint16_t));
    return n;
}

static int kkc_candidate_count(KkcWorkspace *ws, int seg_idx) {
    uint16_t idx[KKC_MAX_CANDIDATES];
    return build_candidate_list(ws, seg_idx, idx, KKC_MAX_CANDIDATES);
}

/* nth 候補の表記を out_buf に書く。戻り値は表記バイト長、範囲外は -1 */
static int kkc_get_candidate(KkcWorkspace *ws, int seg_idx, int nth,
                      char *out_buf, size_t out_buf_size) {
    /* candfast: 候補0は常に選択ノードなので、候補リストを
     * 構築せず表記を直接返す (描画経路は全セグメントの
     * 第1候補を取るため、ここが効く)。 */
    if (nth == 0 && seg_idx >= 0 && seg_idx < ws->segment_count) {
        const LatticeNode *n = &ws->node_pool[ws->segments[seg_idx].node_idx];
        const char *surf = node_surface(ws, n);
        if ((size_t)n->surf_len + 1 > out_buf_size) return -1;
        memcpy(out_buf, surf, n->surf_len);
        out_buf[n->surf_len] = '\0';
        return n->surf_len;
    }
    uint16_t idx[KKC_MAX_CANDIDATES];
    int count = build_candidate_list(ws, seg_idx, idx, KKC_MAX_CANDIDATES);
    if (nth < 0 || nth >= count) return -1;
    const KkcSegment *seg = &ws->segments[seg_idx];
    int rlen = seg->end_pos - seg->start_pos;
    const char *reading = ws->input_buf + seg->start_pos;

    char tmp[KKC_MAX_INPUT_BYTES + 1];
    const char *surf;
    int surf_len;
    if (idx[nth] == KKC_NODE_NONE) {
        surf = reading;
        surf_len = rlen;
    } else if (idx[nth] == (uint16_t)(KKC_NODE_NONE - 1)) {
        to_katakana(tmp, reading, rlen);
        surf = tmp;
        surf_len = rlen;
    } else {
        const LatticeNode *n = &ws->node_pool[idx[nth]];
        surf = node_surface(ws, n);
        surf_len = n->surf_len;
    }
    if ((size_t)surf_len + 1 > out_buf_size) return -1;
    memcpy(out_buf, surf, (size_t)surf_len);
    out_buf[surf_len] = '\0';
    return surf_len;
}

/* 文節 seg_idx を表記 surf で確定として学習する。
 * 切り直された文節は境界学習もセットで記録する (境界だけでは
 * 表記が直らないため単語学習と併用が前提)。切り直していない
 * 文節の境界は学習しない。かな確定は原則単語学習しないが、
 * 1かな助詞 (は等) だけは小さいボーナスで学習し、競合する
 * 誤学習 (は->葉) を減衰させる逃げ道にする。切り直し自体は
 * かな確定でも境界として記録する。 */
static int kkc_learn_commit_surface(KkcDict *dict, KkcWorkspace *ws,
                             int seg_idx, const char *surf) {
    int st, en, rc = 0;
    if (!surf) return -1;
    if (kkc_segment_range(ws, seg_idx, &st, &en) != 0) return -1;
    char yomi[KKC_MAX_INPUT_BYTES + 1];
    memcpy(yomi, ws->input_buf + st, (size_t)(en - st));
    yomi[en - st] = '\0';
    if (ws->segments[seg_idx].resized) {
        /* 次文節先頭2かなをキーに含める (文末文節は空) */
        int in_len = (int)strlen(ws->input_buf);
        char next[KKC_BOUNDARY_MAX_NEXT + 1];
        int nlen = 0;
        int pos = en;
        while (pos < in_len && nlen < KKC_BOUNDARY_MAX_NEXT) {
            int step = 0;
            extract_sjis_char((const uint8_t *)ws->input_buf + pos,
                              in_len - pos, &step);
            if (nlen + step > KKC_BOUNDARY_MAX_NEXT) break;
            memcpy(next + nlen, ws->input_buf + pos, (size_t)step);
            nlen += step;
            pos += step;
        }
        next[nlen] = '\0';
        boundary_learn(dict, (const uint8_t *)yomi, en - st,
                       (const uint8_t *)next, nlen,
                       (const uint8_t *)surf, (int)strlen(surf));
    }
    /* 1かな読みでは、確定表記と競合する学習を減衰させる */
    learn_decay_competitors(dict, (const uint8_t *)yomi, en - st,
                            (const uint8_t *)surf, (int)strlen(surf));
    if (strcmp(yomi, surf) == 0 &&
        !is_particle_yomi((const uint8_t *)yomi, en - st)) {
        return 0;  /* かな確定は単語学習しない (1かな助詞を除く) */
    }
    rc = kkc_learn_add(dict, yomi, surf);
    return rc;
}

/* 文節 seg_idx の nth 候補を確定として学習する */
static int kkc_learn_commit(KkcDict *dict, KkcWorkspace *ws,
                     int seg_idx, int nth) {
    char surf[256];
    if (kkc_get_candidate(ws, seg_idx, nth, surf, sizeof(surf)) < 0)
        return -1;
    return kkc_learn_commit_surface(dict, ws, seg_idx, surf);
}

/* =========================================================
 * 文節伸縮 (anthy_resize_segment 相当)
 * 文節 seg_idx の読み範囲を delta_chars 文字だけ伸縮し、
 * その文節以降を再変換する。前の文節は固定。
 * 戻り値は新しい文節数、失敗時 -1 (文節は変更しない)。
 * 追加の辞書読み込みは行わない (ラティス内のノードのみ使う)。
 * ========================================================= */
static int sjis_step(const char *p, int rem) {
    int step = 0;
    extract_sjis_char((const uint8_t *)p, rem, &step);
    return step;
}

static int kkc_resize_segment(KkcDict *dict, KkcWorkspace *ws,
                       int seg_idx, int delta_chars) {
    if (seg_idx < 0 || seg_idx >= ws->segment_count || delta_chars == 0) {
        return -1;
    }
    int in_len = (int)strlen(ws->input_buf);
    KkcSegment *seg = &ws->segments[seg_idx];
    int start = seg->start_pos;
    int new_end = seg->end_pos;

    if (delta_chars > 0) {
        for (int i = 0; i < delta_chars; i++) {
            if (new_end >= in_len) return -1;
            new_end += sjis_step(ws->input_buf + new_end, in_len - new_end);
        }
    } else {
        for (int i = 0; i < -delta_chars; i++) {
            /* start から走査して1文字手前の境界を求める */
            int pos = start, prev = start;
            while (pos < new_end) {
                prev = pos;
                pos += sjis_step(ws->input_buf + pos, in_len - pos);
            }
            if (prev <= start) return -1;  /* これ以上縮められない */
            new_end = prev;
        }
    }
    if (new_end <= start || new_end > in_len) return -1;

    /* 新しい読み範囲の最良ノードを選ぶ (前文節との連接込み) */
    uint8_t prev_rid = POS_BOS_EOS;
    if (seg_idx > 0) {
        prev_rid = ws->node_pool[ws->segments[seg_idx - 1].node_idx].right_id;
    }
    uint16_t best_node = KKC_NODE_NONE;
    int32_t best_cost = 0x7FFFFFFFL;
    for (uint16_t ni = ws->pos_heads[start];
         ni != KKC_NODE_NONE;
         ni = ws->node_pool[ni].next_idx) {
        const LatticeNode *n = &ws->node_pool[ni];
        if (n->end_pos != new_end) continue;
        int32_t c = (int32_t)get_conn_cost(dict, prev_rid, n->left_id) +
                    n->word_cost;
        if (c < best_cost) {
            best_cost = c;
            best_node = ni;
        }
    }
    if (best_node == KKC_NODE_NONE) {
        /* 候補剪定でラティスに無い場合、その読み範囲だけ
         * 剪定なしで辞書を引き直す */
        const uint8_t *input = (const uint8_t *)ws->input_buf;
        int rem = in_len - start;
        uint32_t key32 = make_search_key32(input + start, rem);
        const BucketIndex *bkt = find_bucket_2level(dict, key32);
        if (bkt != NULL) {
            ws->scan_target_end = (int16_t)new_end;
            ws->pos_candidates = 0;
            scan_bucket(dict, ws, input, start, rem, bkt,
                        bucket_length(dict, bkt));
            ws->scan_target_end = -1;
        }
        for (uint16_t ni = ws->pos_heads[start];
             ni != KKC_NODE_NONE;
             ni = ws->node_pool[ni].next_idx) {
            const LatticeNode *n = &ws->node_pool[ni];
            if (n->end_pos != new_end) continue;
            int32_t c = (int32_t)get_conn_cost(dict, prev_rid, n->left_id) +
                        n->word_cost;
            if (c < best_cost) {
                best_cost = c;
                best_node = ni;
            }
        }
        if (best_node == KKC_NODE_NONE) {
            /* 辞書にその読み範囲の単語が無い (例: あめ -> あめな)。
             * Anthy/sj3 と同様、文節境界は必ず動かせるようにする:
             * 範囲内で最も長い頭部ノードの候補それぞれに、残りの
             * 読みをそのまま付けた合成ノードを作る (雨な/編めな等)。
             * これが無いと伸ばし操作が何度押しても失敗し続ける。 */
            int head_end = start;
            for (uint16_t ni = ws->pos_heads[start];
                 ni != KKC_NODE_NONE;
                 ni = ws->node_pool[ni].next_idx) {
                const LatticeNode *n = &ws->node_pool[ni];
                if (n->end_pos > head_end && n->end_pos < new_end)
                    head_end = n->end_pos;
            }
            if (head_end > start) {
                /* 追加で pos_heads が変わるので頭部候補を控える */
                uint16_t heads[64];
                int nheads = 0;
                for (uint16_t ni = ws->pos_heads[start];
                     ni != KKC_NODE_NONE && nheads < 64;
                     ni = ws->node_pool[ni].next_idx) {
                    if (ws->node_pool[ni].end_pos == head_end)
                        heads[nheads++] = ni;
                }
                for (int hi = 0; hi < nheads; hi++) {
                    const LatticeNode *h = &ws->node_pool[heads[hi]];
                    char surf[KKC_MAX_INPUT_BYTES + 1];
                    int slen = h->surf_len;
                    int suffix_len = new_end - head_end;
                    if (slen + suffix_len > KKC_MAX_INPUT_BYTES)
                        continue;
                    memcpy(surf, node_surface(ws, h), (size_t)slen);
                    memcpy(surf + slen, ws->input_buf + head_end,
                           (size_t)suffix_len);
                    add_lattice_node(ws, (uint8_t)start,
                                     (uint8_t)new_end,
                                     h->left_id, h->right_id,
                                     (int16_t)(h->word_cost + 1000),
                                     (const uint8_t *)surf,
                                     (uint8_t)(slen + suffix_len));
                }
            } else {
                /* 頭部候補すら無い場合は読みそのままの未知語 */
                add_lattice_node(ws, (uint8_t)start, (uint8_t)new_end,
                                 POS_BOS_EOS, POS_BOS_EOS,
                                 UNKNOWN_WORD_COST, NULL,
                                 (uint8_t)(new_end - start));
            }
            for (uint16_t ni = ws->pos_heads[start];
                 ni != KKC_NODE_NONE;
                 ni = ws->node_pool[ni].next_idx) {
                const LatticeNode *n = &ws->node_pool[ni];
                if (n->end_pos != new_end) continue;
                int32_t c = (int32_t)get_conn_cost(dict, prev_rid,
                                                   n->left_id) +
                            n->word_cost;
                if (c < best_cost) {
                    best_cost = c;
                    best_node = ni;
                }
            }
            if (best_node == KKC_NODE_NONE) return -1;  /* プール枯渇 */
        }
    }

    /* 残りを再変換 */
    uint16_t trace[KKC_MAX_INPUT_BYTES];
    int trace_len = 0;
    if (new_end < in_len) {
        beam_search(dict, ws, in_len, new_end,
                    ws->node_pool[best_node].right_id,
                    trace, &trace_len);
        if (trace_len == 0) return -1;
    }
    if (seg_idx + 1 + trace_len > KKC_MAX_SEGMENTS) return -1;

    seg->end_pos = (uint8_t)new_end;
    seg->node_idx = best_node;
    seg->resized = 1;  /* 確定時に境界学習する */
    ws->cand_gen++;  /* 候補リストキャッシュ無効化 */
    ws->segment_count = (uint8_t)(seg_idx + 1);
    for (int i = trace_len - 1; i >= 0; i--) {
        const LatticeNode *n = &ws->node_pool[trace[i]];
        KkcSegment *s2 = &ws->segments[ws->segment_count++];
        s2->start_pos = n->start_pos;
        s2->end_pos   = n->end_pos;
        s2->node_idx  = trace[i];
        s2->resized   = 0;  /* 再変換で作り直された文節 */
    }
    return ws->segment_count;
}


/* =========================================================
 * 公開API (mzcjr.h)
 * ========================================================= */

long mzcjr_work_size(void) {
    return (long)sizeof(MzcjrContext);
}

const char *mzcjr_version(void) {
    return MZCJR_VERSION;
}

static int copy_path(char *dst, const char *src) {
    size_t len;
    if (!src) { dst[0] = '\0'; return 0; }
    len = strlen(src);
    if (len >= MZCJR_PATH_MAX) return -1;
    memcpy(dst, src, len + 1);
    return 0;
}

int mzcjr_init(const mzcjr_config *cfg) {
    MzcjrContext *ctx;
    int rc;

    if (g_ctx) return -12;  /* 二重初期化 */
    if (!cfg || !cfg->dict_path || !cfg->work_buf ||
        !cfg->open || !cfg->seek || !cfg->read || !cfg->close) {
        return -10;
    }
    if ((cfg->study_path || cfg->user_dict_path) &&
        (!cfg->open_rw || !cfg->write)) {
        return -10;
    }
    if (cfg->work_size < (long)sizeof(MzcjrContext)) {
        return -11;
    }
    if ((uintptr_t)cfg->work_buf & 1U) {
        return -10;  /* 偶数アライメント必須 */
    }

    ctx = (MzcjrContext *)cfg->work_buf;
    memset(ctx, 0, sizeof(MzcjrContext));
    ctx->cfg = *cfg;
    ctx->dict.io = &ctx->cfg;
    ctx->dict.handle = -1;
    if (copy_path(ctx->dict_path, cfg->dict_path) != 0 ||
        copy_path(ctx->user_dict_path, cfg->user_dict_path) != 0 ||
        copy_path(ctx->study_path, cfg->study_path) != 0) {
        memset(ctx, 0, sizeof(MzcjrContext));
        return -10;
    }
    ctx->user_dict_state = ctx->user_dict_path[0] ?
        MZCJR_LAZY_PENDING : MZCJR_LAZY_NONE;
    ctx->study_state = ctx->study_path[0] ?
        MZCJR_LAZY_PENDING : MZCJR_LAZY_NONE;

    /* メイン辞書は組み込み時に開いて保持する */
    rc = kkc_open_dict(&ctx->dict, ctx->dict_path);
    if (rc != 0) {
        memset(ctx, 0, sizeof(MzcjrContext));
        return rc;
    }
    ctx->initialized = 1;
    g_ctx = ctx;
    return 0;
}

void mzcjr_quit(void) {
    MzcjrContext *ctx = g_ctx;
    if (!ctx) return;
    if (!ctx->suppress_lazy) {
        if (ctx->dict.learn_dirty && ctx->study_path[0]) {
            kkc_learn_save(ctx);
        }
        if (ctx->dict.user_dirty && ctx->user_dict_path[0]) {
            user_save(ctx);
        }
    }
    kkc_close_dict(&ctx->dict);
    g_ctx = NULL;
    memset(ctx, 0, sizeof(MzcjrContext));
}

int mzcjr_flush(void) {
    MzcjrContext *ctx = g_ctx;
    if (!ctx) return 0;
    if (!ctx->dict.learn_dirty && !ctx->dict.user_dirty) {
        return 0;  /* 未変更時は書かない */
    }
    if (ctx->suppress_lazy) return -2;
    if (ctx->dict.learn_dirty && ctx->study_path[0]) {
        if (kkc_learn_save(ctx) < 0) return -1;
        if (ctx->study_state == MZCJR_LAZY_OPEN_FAILED ||
            ctx->study_state == MZCJR_LAZY_PENDING) {
            ctx->study_state = MZCJR_LAZY_LOADED;
        }
    }
    if (ctx->dict.user_dirty && ctx->user_dict_path[0]) {
        if (user_save(ctx) < 0) return -1;
        ctx->user_dict_state = MZCJR_LAZY_LOADED;
    }
    return 0;
}

void mzcjr_suppress_lazy(int on) {
    if (g_ctx) g_ctx->suppress_lazy = on ? 1 : 0;
}

void mzcjr_stats(mzcjr_stats_t *out) {
    MzcjrContext *ctx = g_ctx;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->work_size = (long)sizeof(MzcjrContext);
    if (!ctx) return;
    out->initialized = ctx->initialized;
    out->dict_version = ctx->dict.version;
    out->pos_count = ctx->dict.pos_count;
    out->bucket_count = ctx->dict.bucket_count;
    out->dict_file_size = (long)ctx->dict.file_size;
    out->max_bucket_size = (long)ctx->dict.max_bucket_size;
    out->last_read_bytes = (long)ctx->dict.stat_read_bytes;
    out->last_seeks = (long)ctx->dict.stat_seeks;
    out->user_dict_state = ctx->user_dict_state;
    out->user_dict_entries = ctx->dict.user_count;
    out->user_dict_truncated = ctx->dict.user_truncated;
    out->user_dict_dirty = ctx->dict.user_dirty;
    out->study_state = ctx->study_state;
    out->study_dirty = ctx->dict.learn_dirty;
    out->suppress_lazy = ctx->suppress_lazy;
    for (int i = 0; i < KKC_LEARN_ENTRIES; i++) {
        if (ctx->dict.learn[i].yomi_len != 0 &&
            ctx->dict.learn[i].bonus != 0) out->study_entries++;
    }
    for (int i = 0; i < KKC_BOUNDARY_ENTRIES; i++) {
        if (ctx->dict.boundary[i].yomi_len != 0)
            out->boundary_entries++;
    }
}

/* 学習ファイルの遅延読み込み。抑制中・読み込み済み・失敗確定時は
 * 何もしない。失敗 (ファイル無し含む) は状態に残して継続する。 */
static void ensure_study_loaded(MzcjrContext *ctx) {
    if (ctx->study_state != MZCJR_LAZY_PENDING) return;
    if (ctx->suppress_lazy) return;
    ctx->study_state = (kkc_learn_load(ctx) >= 0) ?
        MZCJR_LAZY_LOADED : MZCJR_LAZY_OPEN_FAILED;
}

/* ユーザー辞書の遅延読み込み。抑制中・読み込み済み時は
 * 何もしない。失敗確定時も変換では再試行しない (登録・削除
 * API からは force で再試行する)。無ければ空で作成される。 */
static void ensure_user_loaded(MzcjrContext *ctx, int force) {
    if (ctx->user_dict_state == MZCJR_LAZY_NONE ||
        ctx->user_dict_state == MZCJR_LAZY_LOADED) {
        return;
    }
    if (ctx->user_dict_state == MZCJR_LAZY_OPEN_FAILED && !force) {
        return;
    }
    if (ctx->suppress_lazy) return;
    ctx->user_dict_state = (user_load(ctx) >= 0) ?
        MZCJR_LAZY_LOADED : MZCJR_LAZY_OPEN_FAILED;
}

int mzcjr_convert(const char *yomi_sjis, char *out_buf,
                  size_t out_buf_size) {
    if (!g_ctx) return -1;
    ensure_study_loaded(g_ctx);
    ensure_user_loaded(g_ctx, 0);
    return kkc_convert(&g_ctx->dict, &g_ctx->ws, yomi_sjis,
                       out_buf, out_buf_size);
}

int mzcjr_segment_count(void) {
    return g_ctx ? kkc_segment_count(&g_ctx->ws) : 0;
}

int mzcjr_segment_range(int seg_idx, int *start_pos, int *end_pos) {
    if (!g_ctx) return -1;
    return kkc_segment_range(&g_ctx->ws, seg_idx, start_pos, end_pos);
}

int mzcjr_candidate_count(int seg_idx) {
    return g_ctx ? kkc_candidate_count(&g_ctx->ws, seg_idx) : 0;
}

int mzcjr_get_candidate(int seg_idx, int nth, char *out_buf,
                        size_t out_buf_size) {
    if (!g_ctx) return -1;
    return kkc_get_candidate(&g_ctx->ws, seg_idx, nth,
                             out_buf, out_buf_size);
}

int mzcjr_resize_segment(int seg_idx, int delta_chars) {
    if (!g_ctx) return -1;
    return kkc_resize_segment(&g_ctx->dict, &g_ctx->ws,
                              seg_idx, delta_chars);
}

int mzcjr_learn_commit(int seg_idx, int nth) {
    int rc;
    if (!g_ctx) return -1;
    ensure_study_loaded(g_ctx);
    rc = kkc_learn_commit(&g_ctx->dict, &g_ctx->ws, seg_idx, nth);
    if (rc == 0) mzcjr_flush();  /* 確定ごとに書き戻す (抑制中は保留) */
    return rc;
}

int mzcjr_learn_add(const char *yomi_sjis, const char *surf_sjis) {
    int rc;
    if (!g_ctx) return -1;
    ensure_study_loaded(g_ctx);
    rc = kkc_learn_add(&g_ctx->dict, yomi_sjis, surf_sjis);
    if (rc == 0) mzcjr_flush();
    return rc;
}

int mzcjr_learn_commit_surface(int seg_idx, const char *surf_sjis) {
    int rc;
    if (!g_ctx) return -1;
    ensure_study_loaded(g_ctx);
    rc = kkc_learn_commit_surface(&g_ctx->dict, &g_ctx->ws,
                                  seg_idx, surf_sjis);
    if (rc == 0) mzcjr_flush();
    return rc;
}

int mzcjr_learn_boundary(const char *yomi_sjis,
                         const char *next_head_sjis,
                         const char *surf_sjis) {
    int rc;
    if (!g_ctx || !yomi_sjis || !surf_sjis) return -1;
    ensure_study_loaded(g_ctx);
    rc = boundary_learn(&g_ctx->dict,
                        (const uint8_t *)yomi_sjis,
                        (int)strlen(yomi_sjis),
                        (const uint8_t *)(next_head_sjis ?
                                          next_head_sjis : ""),
                        next_head_sjis ?
                            (int)strlen(next_head_sjis) : 0,
                        (const uint8_t *)surf_sjis,
                        (int)strlen(surf_sjis));
    if (rc == 0) {
        /* 単語学習もセットで記録する */
        kkc_learn_add(&g_ctx->dict, yomi_sjis, surf_sjis);
        mzcjr_flush();
    }
    return rc;
}

/* 登録・削除の共通前処理。遅延未読み込みなら先に読み込む
 * (既存内容を消さないため)。戻り値は公開APIのエラーコード。 */
static int user_prepare(MzcjrContext *ctx) {
    if (!ctx->user_dict_path[0]) return -1;
    if (ctx->suppress_lazy) return -2;
    ensure_user_loaded(ctx, 1);
    if (ctx->user_dict_state != MZCJR_LAZY_LOADED) return -1;
    return 0;
}

static int user_word_valid(const char *yomi, const char *surf) {
    if (!yomi || !surf) return 0;
    size_t ylen = strlen(yomi), slen = strlen(surf);
    if (ylen == 0 || ylen > KKC_USER_MAX_LEN ||
        slen == 0 || slen > KKC_USER_MAX_LEN) {
        return 0;
    }
    for (size_t i = 0; i < ylen; i++) {
        if (yomi[i] == '\t' || yomi[i] == '\n' || yomi[i] == '\r') return 0;
    }
    for (size_t i = 0; i < slen; i++) {
        if (surf[i] == '\t' || surf[i] == '\n' || surf[i] == '\r') return 0;
    }
    return 1;
}

int mzcjr_add_word(const char *yomi_sjis, const char *surf_sjis,
                   const char *pos_label_sjis) {
    MzcjrContext *ctx = g_ctx;
    if (!ctx) return -1;
    if (!user_word_valid(yomi_sjis, surf_sjis)) return -1;
    int rc = user_prepare(ctx);
    if (rc != 0) return rc;
    rc = user_add_entry(&ctx->dict, yomi_sjis, (int)strlen(yomi_sjis),
                        surf_sjis, (int)strlen(surf_sjis),
                        user_pos_from_label(pos_label_sjis));
    if (rc != 0) return rc;  /* -3: 表/プール満杯 */
    ctx->dict.user_dirty = 1;
    if (user_save(ctx) < 0) return -1;  /* dirty のまま flush で再試行可 */
    return 0;
}

int mzcjr_delete_word(const char *yomi_sjis, const char *surf_sjis,
                      const char *pos_label_sjis) {
    MzcjrContext *ctx = g_ctx;
    if (!ctx) return -1;
    if (!user_word_valid(yomi_sjis, surf_sjis)) return -1;
    int rc = user_prepare(ctx);
    if (rc != 0) return rc;
    KkcDict *dict = &ctx->dict;
    int idx = user_find(dict, yomi_sjis, (int)strlen(yomi_sjis),
                        surf_sjis, (int)strlen(surf_sjis));
    if (idx < 0) return -4;
    if (pos_label_sjis && pos_label_sjis[0] &&
        dict->user[idx].pos !=
            (uint8_t)user_pos_from_label(pos_label_sjis)) {
        return -4;
    }
    /* エントリ順とプール内文字列順の一致を保つため詰める */
    memmove(&dict->user[idx], &dict->user[idx + 1],
            (size_t)(dict->user_count - idx - 1) * sizeof(KkcUserEntry));
    dict->user_count--;
    dict->user_dirty = 1;
    if (user_save(ctx) < 0) return -1;
    return 0;
}
