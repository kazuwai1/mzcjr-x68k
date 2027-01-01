# Dictionary

The main dictionary `MZCJR.DIC` (M68D format v4) is generated
from the Mozc OSS dictionary data with `../tools/build_dic.py`
using its defaults:

- `--max-cost 6000` (about 227k of 1.28M entries kept)
- `--pos-count 160` (2,672 POS ids coarsened to 157 clusters)
- soft-min connection-matrix aggregation, tau=1000
- `--word-cost-scale 0.7`, `--katakana-penalty 800`,
  `--hiragana-penalty 500`
- connection costs quantized to int8 with step 64
- `--kakari-particle-bonus 500` (係助詞 cluster outgoing
  connection discount; corrects aggregation inflation)

Result: about 5.5MB, 3,978 buckets, max bucket about 56KB.
Average conversion reads about 12.8KB with about 11 seeks
(20-sentence test set, bucket cache enabled).

The dictionary binary is not kept in this tree; it is
distributed separately as a release asset (dictionary + README +
license), like the sj3 dictionary release. To generate it
yourself, obtain `src/data/dictionary_oss/` from the Mozc
repository (https://github.com/google/mozc; that data is not
redistributed here) and run:

```
python3 ../tools/build_dic.py \
  --dict mozc/src/data/dictionary_oss/dictionary0*.txt \
  --conn mozc/src/data/dictionary_oss/connection_single_column.txt \
  --id-def mozc/src/data/dictionary_oss/id.def \
  --out MZCJR.DIC
```

The generated dictionary is a derivative of the Mozc OSS
dictionary data; redistribution must include
`../licenses/MOZC-LICENSE`. The user dictionary
`MUSERDIC.TXT` and learning file `MLEARN.DAT` are created by
the driver when missing, so no initial files are needed here.
