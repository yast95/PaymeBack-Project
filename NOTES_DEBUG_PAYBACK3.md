# NOTES DE DEBUG — Payback 3 natif sur PC (runtime Unicorn ARM64)

> Fichier de passation : tout ce qui a été fait, ce qui marche, ce qui a échoué, et quoi faire ensuite.
> Dernière mise à jour : 2026-12-24 ~12:40 (session en cours).
> Langue : français (utilisateur). Le code/les logs sont en anglais.

---

## 0. Résumé ultra-court (à lire en premier)

- Le jeu se lance via `play_native.exe` (ou `py -3 -X jit runtime/a64runtime.py ...`).
- Écran noir ~7 min = normal (émulation ARM64 de `libpayback3.so` version 3.0.6).
- **Problème actuel** : après ~6 min de chargement, crash `assert` dans
  `ROAD_CheckWorldSignature()` (Source/Road.cpp:2533, expr 0).
- **Cause du crash** : la table mondiale (55147 enregistrements) est **vide**
  (`count=0` à l'adresse `IMAGE_BASE+0x45607c8`), donc le hash de vérification
  ne correspond pas (`0` au lieu de `0xe71157a0`).
- **Ce qu'on a découvert aujourd'hui** :
  1. Le thread `t27` (fonction `0x3d28cc`) = chargement/génération du monde.
     Il est créé par `pthread_create(start=0x403d28cc)`.
  2. `t27` commence par `0x4a120c` (lecture de `WorldCache.bin` → absent → échec),
     puis appelle `0x50aa84` qui **attend un drapeau d'init** à `0x4537a644 == 1`.
  3. Ce drapeau est posé à la fin de la fonction d'init `0x50b494` exécutée par
     le thread `t19`. Cette init enfile ~28 lots de 32 « jobs » de calcul lourd
     (tables de bruit/lookup, boucles float avec `fsqrt`/`fdiv`) dans un pool
     de 6 threads (`0x39af14`), via `0x39afc0` (enqueue) et attend avec `0x39b08c`.
  4. Dans l'émulateur **les jobs tournent un par un** (pas de vrai parallélisme) :
     ~1,3 s par job, ~32 jobs par lot → ~45 s par lot → **~20 min** pour finir
     l'init. Or la boucle d'écran de chargement du thread principal (`0x3a1788`)
     se termine à **~375 s** et appelle la vérification du monde → crash.
  5. Test `PB_POKE="0x4537a644=1"` (forcer le drapeau) : `t27` passe tout de suite
     à `0x49254c` (génération du monde) qui **termine en < 60 s**, puis `t27`
     attend un acquittement (byte `0x4449205a == 1`, condvar `0x44492614`,
     boucle à `0x3d2920..0x3d2934`). **MAIS** la table de signature reste vide
     (`count=0`) → l'assert tombe quand même à ~375 s.
     → Donc `0x49254c` ne remplit PAS la table de signature ; le constructeur
     d'enregistrements (`0x489f44`/`0x489e50`, `qsort` à `0x48cb48`) n'a
     **jamais été appelé** (sonde `0x489f44` : 0 hit).
  6. Un appel `[LIBC] qsort(base=0x50036470, n=0, size=8, compar=0x404b4718)`
     a bien eu lieu pendant le chargement (notre `qsort` coopératif marche).

---

## 1. Comment lancer / tester

Depuis `D:\PaymeBack-Project-main\PaymeBack-Project-main` :

```bash
# Lancement normal (play_native.exe fait ça pour toi)
py -3 -X jit runtime/a64runtime.py --call all --timeout 900 --enable-vk-bridge --hold 900
```

Options utiles (variables d'environnement) :

| Variable | Effet |
|---|---|
| `PB_PROBES="0x3a1788,0x479cdc,..."` | log `[PROBE] addr hit#n thread x0 x1 x2 lr` à chaque entrée (max 40/addr) |
| `PB_POKE="0x4537a644=1,..."` | écrit un word 32 bits en mémoire après chargement ELF (RVA ou VA) |
| `PB_WATCH_ADDR` / `PB_WATCH_LEN` | watchpoint écriture mémoire |
| `PB_NATIVE_STUBS` / `PB_NO_NATIVE_STUBS` | active/désactive les stubs natifs |
| `PB_TRACE_STDIO` | trace stdio |

- Le launcher signé `play_native.exe` (v1.1.0.0, `CN=y.as95`) lance le runtime
  avec Python 3.14 `-X jit`, `PYTHON_JIT=1`.
- Unicorn 2.1.4 patché (3 patches : VirtualAlloc JIT eager, setjmp/longjmp MASM,
  choose_vector_type=0), build LTCG, installé dans site-packages Python 3.14 ;
  backup dans `tools/unicorn_local/unicorn.dll`, sources `.tmp/unicorn-2.1.4`.
- Compilation MSVC directe (sans vcvars, `reg.exe` blacklisté) :
  `C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.51.36231`,
  Windows SDK `10.0.26100.0`. Fichiers : `.tmp/play_native_launcher.c`,
  `runtime/vk_bridge/vk_bridge.cpp`.

---

## 2. Fichiers importants

| Fichier | Rôle |
|---|---|
| `runtime/a64runtime.py` | runtime principal (ELF loader, Unicorn, scheduler coopératif, stubs libc/pthread/JNI/AAssetManager/Vulkan) |
| `runtime/vk_bridge/vk_bridge.cpp` | pont Vulkan natif + écran de chargement GDI (barre 24 segments, %, pied de page « Creator: y.as95 (Discord) ») |
| `runtime/vk_bridge.py` | wrapper ctypes, `set_loading()` |
| `runtime/disasm.py` | désassembleur rapide : `py -3 runtime/disasm.py 0x403d28cc 60` |
| `.tmp/find_refs.py` | scanner adrp+add/mem vers une adresse |
| `.tmp/find_callers.py` | scanner des `bl` vers une adresse |
| `.tmp/find_fnstart.py` | retrouve le prologue d'une fonction |
| `extracted/arm64/lib/arm64-v8a/libpayback3.so` | moteur (base image `0x40000000`, `IMAGE_BASE`) |
| `.runtime-data/files/` | fichiers de sauvegarde du jeu (`Backup.sav`, `Payback.ini`, `device_id`) |
| `play_native.exe` | launcher final signé |

Logs de référence :
- `.tmp/probe1.log`, `.tmp/probe2.log` : runs sans patch → assert à ~375 s, `count=0`.
- `.tmp/poke1.log` : run avec `PB_POKE="0x4537a644=1"` → monde généré, mais assert quand même (table signature vide).

---

## 3. Ce qui a été corrigé et qui MARCHE

1. **Lancement natif** : Unicorn ARM64 + pont Vulkan → fenêtre + rendu OK.
2. **Signature créateur** : `play_native.exe` signé `CN=y.as95`, texte dans l'écran de chargement.
3. **Perf** : Unicorn LTCG (setup 52,9 s → 44,6 s), Python JIT, stubs natifs memcpy/memset.
   Limite confirmée : ~89 % du temps est dans `emu_start` (pas de boucle chaude évitable).
4. **Barre de chargement** : overlay GDI `vkb_set_loading(percent, status)` piloté par `Runtime._tick_loading()`.
5. **`qsort` / `bsearch`** coopératifs (thread « qsort » + comparateur émulé) dans `a64runtime.py`.
6. **`rand`/`srand`/`rand_r`/`random`/`srandom`** : réimplémentation Bionic exacte
   (NetBSD `random.c` avec `USE_BETTER_RANDOM`, table 31 constantes `_BIONIC_RANDTBL`,
   310 warm-ups dans `srandom`, Park-Miller). Auto-test OK :
   seed 1 → `1804289383, 846930886, 1681692777, 1714636915, 1957747793`.
7. **Diagnostics** : `_backtrace()` (chaîne x29), `__assert2` dump des globals
   `0x45607c8/0x45607fc/0x4560800/0x4560758/0x45607c0/0x45607cc` + hash FNV recalculé,
   `PB_PROBES`, `PB_POKE`.

---

## 4. Adresses / faits techniques clés

- `IMAGE_BASE = 0x40000000`. Les adresses des logs `[PROBE]` sont des **RVA**
  (ex. `0x3a1788` → VA `0x403a1788`).
- `OrigMain` = `0x2eaaf0` (appelé depuis `0x2e96a4`, Main.c), appelé par
  `0x1164d0` (`JNI_OnLoad+0x2b8`) ← `0x426330` (`GameActivity_onCreate+0x1780`).
- `srand` appelé à `0x2eab10` dans `OrigMain` (arg depuis `0x2538e8`).
- Boucle d'écran de chargement : fonction `0x3a1788` (appelée une fois depuis `0x2eaaf0`).
  - `0x3a1a88 : tst w24,#0xff ; b.eq 0x3a1afc` → si w24==0 et `[sp,#0x24]==0` →
    `0x3a1be0 : bl 0x479cdc` = `ROAD_CheckWorldSignature()`.
  - `0x3a1bc8 : bl 0x1d7204 ; tst w0,#0xff ; cset w24, ne` (w24 = résultat de `0x1d7204`).
  - `0x3a21fc : ldr w8,[sp,#0x24] ; cbnz w8, return` sinon `bl 0x479cdc` à `0x3a2204`.
- `ROAD_CheckWorldSignature` = `0x479cdc` (RVA `0x479cdc`).
  Vérifie :
  - `w[+0x45607c8] == 0xd76b` (55147) = count
  - `w[+0x45607fc] == 0x6a0e`, `w[+0x4560800] == 0x7f8a`, `w[+0x4560758] == 0x126b`
  - hash FNV-1a sur `count` enregistrements (ptr `+0x45607c0`, cap `+0x45607cc`,
    taille rec 0x88 ; dwords rec+0x48, rec+0x50, rec+0x2c ; ordre +0x48, +0x50, +0x2c)
    == `0xe71157a0`.
- Thread monde `t27` : `0x3d28cc` :
  ```
  bl 0x10cf50
  bl 0x4a120c            ; charge WorldCache.bin ("rb") ; renvoie 0 si absent
  strb w0, [0x4492010]
  bl 0x50aa84            ; ATTEND flag [0x4537a644]==1 (mutex 0x4537a9b4, cv 0x4537aa54)
  cbz w20, 0x3d2900
  ... 0x3d2900: bl 0x49254c  ; génération du monde
  0x3d2904: bl 0x509e08
  0x3d2908..0x3d2934: attend byte [0x4449205a]==1 (mutex 0x44492508, cv 0x44492614)
  0x3d2938..: bl 0x4a2144(w19), bl 0x187138, bl 0x4549a4, bl 0x3fec50, bl 0x1bda18,
             bl 0x209794, puis écrit 0x3f7fbe77 à [0x444920a4+...] (0x444920fe?),
             retourne.
  ```
- Fonction d'init `t19` : entrée thread `0x50b494` (créée par `pthread_create(start=0x4050b494)`).
  - Enfile des jobs via `0x39afc0(fn=0x52ef94, ctx)` (jobs : `0x52c710`, `0x52f604`, ...)
    par lots de 32, puis attend via `0x39b08c` (cv `0x442874a0`, mutex `0x44287448`).
  - Pool de 6 workers `0x39af14` (mutex `0x44287448`, cv `0x44287470`).
  - À la fin (0x50f334..0x50f34c) : lock mutex `0x4537a9b4`, `[0x4537a644]=1`,
    broadcast cv `0x4537aa54`, unlock.
  - Les jobs sont du calcul pur (aucun import libm ; juste `__stack_chk_fail`/`snprintf`
    en PLT). Boucle interne 9 itérations avec `fsqrt`/`fdiv`/NEON ; ~1,3 s/job en émulation.
  - `0x509bac` renvoie `w[0x4537a6fc]` (nb de cœurs, initialisé par l'init → 0 si init
    pas finie) ; `0x49254c` s'en sert : `w26<=1` → 1 thread → génération mono-thread.
- `0x489f44`/`0x489e50` : gros builder d'enregistrements monde (dans ROAD), appelé
  indirectement (`blr` depuis `0x48fbe4`/`0x4aa0b8` via tables `[x20,#0xe0]`),
  contient `qsort` à `0x48cb48` (base `0x4579830`, taille 4, comparateur `0x48ffac`),
  puis `realloc` (`0x5b6a70`) vers `[0x45607c0]`.
- `0x4a120c` : chargement `WorldCache.bin` (fopen PLT `0x5b6690`, chemins `0x5b736`/`0x5d61c`).
- `0x44920d8` : enum de mode (valeurs 1/2 vues dans la boucle de chargement).
- Imports PLT résolus via `Elf` (ex. `0x5cfab0`=`__stack_chk_fail`, `0x5cfab8`=`snprintf`).

---

## 5. Journal des hypothèses / solutions testées

### Solution #0 — Correctifs Unicorn + perfs (FAIT, OK)
- Crashs Unicorn au démarrage → patches Unicorn (VirtualAlloc JIT, setjmp/longjmp, vector type).
- Écran noir long → LTCG, Python JIT, stubs natifs. Limite ~89 % dans `emu_start`.
- Barre de chargement GDI + signature y.as95. Vérifié.

### Solution #1 — `qsort`/`bsearch` non implémentés (FAIT, mais PAS LA CAUSE du crash)
- Hypothèse : le monde n'était pas construit car `qsort` manquant.
- Implémentés (merge sort coopératif + threads comparateur), + `rand`/`srand` Bionic.
- Résultat : toujours `count=0` au moment de l'assert. `qsort` n'était même jamais
  appelé dans le run qui plante. **Insuffisant.**

### Solution #2 — Corriger les adresses de diagnostic (FAIT, diagnostic seulement)
- Le dump lisait `0x5607c8` (octets de code) au lieu de `0x45607c8`. Corrigé.
- Confirme : count=0, f2/f3/f4=0, cap=0, ptr=0 → globals jamais écrits.

### Solution #3 — Sondes `PB_PROBES` (FAIT, a permis de comprendre)
- probe1 : seuls `0x2eaaf0` → `0x3a1788` → `0x479cdc` touchés ; aucun `0x3d28cc`,
  `0x49254c`, `0x489f44`, `0x4a120c`.
- probe2 (large) : **`0x3d28cc` et `0x4a120c` SONT touchés** (thread `t27`, créé par
  `pthread_create`), puis `t27` se bloque sur `pthread_cond_wait(cv=0x4537aa54)`.
  → Le thread monde existe et démarre ; il est bloqué par l'init `t19` inachevée.

### Solution #4 — Forcer le drapeau d'init `PB_POKE="0x4537a644=1"` (TESTÉ — insuffisant seul)
- Résultat (`.tmp/poke1.log`) :
  - `0x3d2900` et `0x49254c` touchés dès ~10 s ; génération monde OK ; `t27` attend
    ensuite l'acquittement à `0x3d292c`.
  - `[LIBC] qsort(base=0x50036470, n=0, size=8, compar=0x404b4718)` appelé (OK).
  - À ~375 s : **même assert**, `count=0` toujours.
- Conclusion : la table de signature (55147 enregistrements) n'est pas construite
  par `0x49254c`. Le builder (`0x489f44`) n'est jamais atteint.

### Piste suivante (À FAIRE) — Solution #5
1. Comprendre pourquoi le builder `0x489f44` n'est jamais appelé :
   - Il est dispatché indirectement depuis `0x48fbe4`/`0x4aa0b8` via `[x20,#0xe0]`.
   - Trouver qui remplit `[x20,#0xe0]` / quelle table de dispatch, et quel événement
     déclenche cet appel (probablement après l'acquittement `0x4449205a` de `t27`,
     ou depuis la boucle principale après le chargement).
2. Comprendre la boucle de chargement `0x3a1788` : pourquoi elle sort à ~375 s
   (w24==0 et `[sp,#0x24]==0`) au lieu d'attendre la fin de la génération/ack.
   - Qui écrit `[0x4449205a]=1` + broadcast `0x44492614` ? (probablement le thread
     principal quand le chargement est fini → mais il part dans l'assert avant).
   - Chercher les refs à `0x4449205a` / `0x44492614` (scanner `find_refs.py`).
3. Si le monde doit attendre l'init `t19` :
   - Soit **accélérer** l'init (les jobs sont du calcul pur avec `fsqrt`/`fdiv` ;
     piste : cache des tables après un premier run complet, ou patch Unicorn softfloat).
   - Soit **différer** la vérification (faire attendre `t1` sur le drapeau d'init +
     la table monde avant `0x3a1be0`) — mais attention : ~20 min d'attente si pas accéléré.
4. Une fois la table remplie : vérifier que le hash FNV == `0xe71157a0` (dépend de
   l'exactitude de `rand`/`qsort`/`srand`). Sinon comparer les champs rec+0x48/+0x50/+0x2c.

### Solution #4 bis — Forcer AUSSI l'acquittement `PB_POKE="0x4537a644=1,0x4449205a=1"` (TESTÉ — nouveau crash, informatif)
- `.tmp/poke2.log` : `t27` ne s'arrête plus à `0x3d292c`, il enchaîne `0x3d294c`
  → `0x4a2144` (`0x4a2168`) → **nouvel assert à 17 s** :
  `ROAD_InitPlots(unsigned char)` (Road.cpp:14203) expr
  `(b[0].x <= kSiteBounds[0].x + kfSiteBoundsSlack) && ...`.
- Interprétation : la génération `0x49254c` a produit des parcelles invalides car
  les **tables de `t19` sont encore à zéro**. Donc l'init `t19` est **obligatoire**
  avant la génération du monde. (À noter : `0x509bac` renvoie `[0x4537a6fc]`
  initialisé à `0x50d37c` par l'init = nb de workers ; 0 → 1 worker.)

### Solution #5 (EN COURS) — `PB_WAIT_INIT=1` : faire attendre `t1` à l'entrée de `0x3a1788`
- Ajout runtime : hook `_hook_wait_init` sur `0x3a1788` (entrée de la boucle de
  chargement) : si `byte[0x4537a644] == 0`, on remet `pc = 0x3a1788` et on park
  `t1` en `sleep` 1 s (les autres threads continuent). Dès que le drapeau est à 1,
  la boucle de chargement démarre normalement (et devrait alors lire les bons
  champs de la struct d'init : `0x4537a68c`, `0x4537a690`, `0x4537a6fc`, ...).
- Run en cours : `.tmp/waitinit1.log` (timeout 5400 s, ~20-40 min attendu).
- Objectif : vérifier que `t19` finit, que `t1` démarre la boucle, que `t27`
  reçoit son acquittement (écrit par un chemin qu'on n'atteint pas sans init),
  que `0x489f44` construit la table et que le hash passe.
- **Ensuite (optimisation indispensable)** : mettre en cache les tables d'init
  pour éviter 20-40 min à chaque lancement :
  - snapshot mémoire (région data image + heap déterministe + état allocateur)
    pris juste après l'init (`0x4050f340`), restauré au démarrage ;
  - + patcher l'entrée du thread init `0x50b494` en `ret` et forcer
    `0x4537a644=1` quand le cache est chargé.

### Solution #5 — RÉSULTAT (`.tmp/waitinit2.log`, ~23 min)
- **Bug scheduler corrigé** : `call()` et `_pump_loop()` n'appelaient
  `_timeout_timedwaits()` QUE quand `_pick_thread()` renvoyait None → un thread
  en `sleep` ne se réveillait jamais tant qu'un autre thread était runnable.
  Corrigé : appel de `_timeout_timedwaits(now)` à chaque itération.
- `PB_WAIT_INIT=1` fonctionne : `t1` parké à `0x3a1788`, poll #1..#591,
  `[WAIT] table init ready after 591 wait(s)` à ~1000 s (~17 min).
- `t20` (thread init `0x50b494`, même thread que `t19` mais tid 20 ici) atteint
  `0x50f340` (pose le flag `0x4537a644`), `t27` se réveille → `0x3d2900` →
  `0x49254c` (génération monde).
- `t1` reprend la boucle de chargement, puis à ~1367 s appelle `0x479cdc` →
  **TOUJOURS l'assert** mais avec de vraies données :
  `[STOP] SIG count=0 (exp 55147) f2=0x917a (exp 0x6a0e) f3=0xb0d3 (exp 0x7f8a) f4=0x0 (exp 0x126b) cap=0 ptr=0x0`
  → f2/f3 non-nuls = la génération `0x49254c` a bien écrit des champs, mais la
  **table de 55147 enregistrements (`0x445607c0` ptr / `0x445607c8` count) est
  toujours vide** au moment où `t1` vérifie.
- `[LIBC] qsort` appelés 3× (n=108, 119, 46) → notre qsort coopératif fonctionne.
- **Nouvelle conclusion clé** : `t1` appelle `ROAD_CheckWorldSignature` **trop tôt**
  par rapport à `t27` qui est encore dans `0x49254c`/qsort. Le builder de la table
  (`0x489f44`, `qsort` à `0x48cb48`, `realloc` → `[0x445607c0]`) n'est pas encore
  exécuté quand `t1` vérifie. Il faut **synchroniser `t1` sur la fin de `t27`**
  (attendre `count == 0xd76b` ou le drapeau de fin de `t27` `0x444920a4 == 0x3f7fbe77`
  écrit à `0x3d2970`), pas seulement sur l'init `t20`.

### Solution #6 — ✅ CORRIGÉ : `PB_WAIT_INIT=1 PB_WAIT_WORLD=1` (`.tmp/waitworld1.log`)
- Deux hooks de synchronisation ajoutés dans `a64runtime.py` (ACTIFS PAR DÉFAUT
  maintenant ; `PB_WAIT_INIT=0` / `PB_WAIT_WORLD=0` pour désactiver) :
  - `_hook_wait_init` sur `0x3a1788` : park `t1` tant que `byte[0x4537a644]==0`
    (init `t20` pas finie).
  - `_hook_wait_world` sur `0x3a1be0` & `0x3a2204` (sites d'appel de
    `ROAD_CheckWorldSignature`) : park `t1` tant que `w[0x445607c8] != 0xd76b`.
- **Résultat `waitworld1` (~23 min) : AUCUN assert, 0 FAULT, 0 UCERR, 0 deadlock.**
  `hold: finished after 1200.2s`, `vk_calls` 20 747 → 58 576 en 50 s (rendu
  continu), `PB_WAIT_WORLD` n'a même jamais eu à bloquer (0 ligne `WAITW`) →
  `t1` n'a pas vérifié trop tôt. **Le crash post-chargement est résolu.**
- **Perf** : benchmark `.tmp/bench_job2.py` (emu_start `count`) → ~30 MIPS sur
  le code des jobs ; l'init ~17 min est du vrai calcul guest (~50 Mds
  d'instructions), pas un bug de stubs. V128 TCG testé (`.tmp/unicorn-build-ltcg`
  + `choose_vector_type` réactivé) → **segfault** (bug Windows TCG vector temps
  confirmé) → chemin scalaire obligatoire, source restaurée.

### Solution #7 (EN COURS) — Cache d'init pour démarrage rapide
- `PB_INIT_CACHE=<path> PB_INIT_CACHE_MODE=save|load` dans `a64runtime.py` :
  - `save` : hook sur `0x50f340` (fin init `t20`), sauvegarde lzma de
    `[0x405bb690..0x4537ec58)` (data/bss image) + `[HEAP_BASE..heap_ptr)` +
    état allocateur (`heap_ptr`, `_blk_addrs`, `_blk_sizes`, `_free_set`, ...).
  - `load` : restaure au démarrage, patch `0x50b494` → `ret` (skip `t20`),
    pose `0x4537a644=1`.
- Run `save` en cours : `.tmp/cache_save.log` → `.runtime-data/init_cache.bin`.
- À valider ensuite : un run `load` doit démarrer directement (~7 min au lieu de
  ~23 min) sans assert, puis intégrer le chargement auto du cache dans
  `play_native.exe`.

---

## 6. Commandes de test prêtes à l'emploi

```bash
cd /d/PaymeBack-Project-main/PaymeBack-Project-main

# Compile check
py -3 -m py_compile runtime/a64runtime.py

# Run de référence (~7 min) — assert attendu
py -3 -X jit runtime/a64runtime.py --call all --timeout 900 --enable-vk-bridge --hold 900 > .tmp/run.log 2>&1

# Run avec drapeau d'init forcé + sondes
PB_POKE="0x4537a644=1" PB_PROBES="0x3d2900,0x49254c,0x489f44,0x489e50,0x479cdc,0x48fbe4,0x4aa0b8,0x3a1be0" \
  py -3 -X jit runtime/a64runtime.py --call all --timeout 1200 --enable-vk-bridge --hold 900 > .tmp/poke1.log 2>&1

# Désassembler / chercher refs
py -3 runtime/disasm.py 0x403d28cc 60
py -3 .tmp/find_refs.py 0x4449205a 0x44492614
py -3 .tmp/find_callers.py 0x4050aa84
```

---

## 7. Pièges connus

- Les logs `[PROBE]` affichent des **RVA** (sans `0x40000000`), `disasm.py` attend une **VA**.
- `[STOP] SIG` lit les globals à `0x45607xx` (pas `0x5607xx`).
- Le scheduler est coopératif : un thread ne lâche la main que s'il bloque/yield ;
  les jobs de `t19` s'exécutent donc **séquentiellement** (pas de parallélisme réel).
- `pthread_cond_wait` libère le mutex puis le réacquiert ; handoff FIFO dans `_mutex_handoff`.
- L'écran de chargement se termine vers ~370-385 s (variable selon le run) — les tests
  doivent durer au moins 450 s pour voir l'assert.
- `PB_POKE` écrit un word 32 bits (pas un byte) : `0x4537a644=1` met 1 dans le word,
  le `ldrb` lit bien 1.

---

## 8. Suite du 2026-12-24 (session suivante) — cache des jobs d'init & Unicorn LTCG

### 8.1 Unicorn LTCG patché enfin utilisé par défaut
- `runtime/a64runtime.py` positionne `LIBUNICORN_PATH` vers `tools/unicorn_local/unicorn.dll`
  (build LTCG patché, 1,85 Mo) avant l'import `unicorn`. Avant ce changement, le runtime chargeait
  le DLL upstream 9,6 Mo de `tools/pylib/unicorn/lib/` (les notes parlaient d'une installation dans
  `C:/Users/Ramzz/...`, profil absent sur cette machine). `PB_UNICORN_UPSTREAM=1` permet de revenir
  à l'upstream. Micro-bench sur un job : ~13,0 MIPS (LTCG) vs ~12,2 MIPS (upstream), ~7 %.
- `tools/unicorn_local/README.txt` documente les 3 patches et la signature `CN=y.as95`.

### 8.2 Solution #6 confirmée : crash post-chargement résolu
- `PB_WAIT_INIT=1 PB_WAIT_WORLD=1` (actifs par défaut) : `.tmp/waitworld1.log` (~23 min),
  **0 assert, 0 FAULT, 0 UCERR, 0 deadlock**, rendu continu (`vk_calls` 13 843 → 58 576 en 72 s).
- `t1` attend le drapeau `0x4537a644` puis la table monde `count=0xd76b` avant `ROAD_CheckWorldSignature`.

### 8.3 Solution #7 améliorée : cache déterministe des jobs d'init (`PB_JOB_CACHE`)
- Le goulot ~17 min est `t20` (`0x50b494`) qui enfile ~900 jobs pur calcul via le dispatcher
  `0x52ef94` → `0x52c710`, `0x52f604`, ... (clé `(fn, w1, w2)` lue dans la struct de job pointée par x0).
- `PB_JOB_CACHE=<path>` (déjà activé par défaut dans `play_native.cmd` vers
  `.runtime-data/job_cache.bin`) :
  - **mode save** (ou cache vide / miss) : hook `UC_HOOK_MEM_WRITE` installé **dynamiquement** pendant
    l'exécution du job uniquement (plage `[0x40000000, 0x60000000)`, hors stacks), enregistre les
    écritures guest par clé `(fn, w1, w2)`, flush lzma+pickle toutes les 100 jobs et à la sortie.
  - **mode load** : au dispatcher, réapplique les écritures mémorisées puis saute directement au
    LR (`save_context(t, pc=lr); yielded=True; emu_stop()`), sans exécuter le TCG du job.
  - Les missed en mode load sont capturés aussi → le cache se complète incrémentalement.
- Validé sur 45 s : 35 hits / 4 misses / 39 entrées, 0 erreur, réapplique ~192 écritures/job
  (images BSS `0x4457a278` + tampons heap `0x562cxxxx`).
- **Avantage clé vs `PB_INIT_CACHE`** (snapshot brut data/bss+heap) : aucun pointeur hôte n'est
  stocké, donc le cache est réutilisable entre processus sans risque de pointeurs périmés.
- Run de construction complète en cours : `.tmp/cache_build.log` (`PB_JOB_CACHE` + `PB_INIT_CACHE`
  save, `--hold 1300`), à valider ensuite par un run `load` (~7 min au lieu de ~23 min attendu).

---

## 9. Session du 2026-12-24 (fin) — 7,2 fps stables, 0 fault, 30 min, recycling des threads

### 9.1 Patch Unicorn LTCG enfin chargé par défaut
- `runtime/a64runtime.py` pose `LIBUNICORN_PATH` = `tools/unicorn_local/unicorn.dll` avant
  `import unicorn` (`PB_UNICORN_UPSTREAM=1` pour revenir à l'upstream 9,6 Mo).
- Jusqu'ici le runtime chargeait le DLL upstream de `tools/pylib/unicorn/lib` ; le DLL patché
  (3 patches Windows TCG, LTCG, 1,85 Mo) était présent mais inutilisé. Micro-bench job :
  ~13,0 MIPS vs ~12,2 MIPS (~7 %).

### 9.2 Solution #6 confirmée (0 crash post-chargement)
- `PB_WAIT_INIT=1 PB_WAIT_WORLD=1` actifs par défaut ; `.tmp/definitive.log` (hold 1800 s) :
  **0 assert, 0 FAULT, 0 UCERR, 0 deadlock**, `table init ready after 387 wait(s)`.

### 9.3 Bug réel corrigé : épuisement des slots TLS/stack (t1561)
- `new_thread()` n'assignait jamais de `tid` libéré : `next_tid` montait à 1561, la formule
  `tls = 0x20001000 + tid*0x4000` et `sp = ... - tid*0x20_0000` sortaient des régions
  TLS (4 Mo / 16 Ko = 255 slots) et stack (512 Mo / 2 Mo = 256 slots) →
  `UC_ERR_WRITE_UNMAPPED` à `0x2cdfefa0` dans `t1561` (`.tmp/clean_long.log`).
- Fix dans `runtime/a64runtime.py` : `free_tids` (min-heap `heapq`), `dead_threads` (gardé
  pour `pthread_join` retval, borné à 4096), `thread_by_handle` cherche les deux dicts,
  `_on_thread_exit` recycle le tid, `new_thread` remet à zéro le bloc TLS 16 Ko du slot
  recyclé. Validé sur un hold 40 s puis le run définitif 30 min.

### 9.4 Résultat définitif (`.tmp/definitive.log`, hold 1800 s, `--autotouch`, capture)
- **~7,2 fps soutenus** : 8 046 `vkQueuePresentKHR` / 1 115 s de rendu actif (après
  ~685 s d'init), ~497 793 appels `vk*` au total, 0 `vk*` non implémenté.
- Frames réelles capturées (`.tmp/finalcaps/vk_0001..0040.bmp`) : logo « A » animé du jeu
  avec bandes colorées et spinner de chargement, `nonzeroPixels` 0 → 13 056/860 784,
  `maxChannel` 242. Le moteur affiche donc son propre rendu Vulkan, pas un écran noir.
- `input_events=614` (autotouch), heap live ~568 Mo / 2048 Mo, 0 faute mémoire.
- Le plafond précédent (~0,08 fps) était mesuré sur l'écran de chargement bloqué ;
  une fois le monde construit, l'émulation atteint ~7 fps (proche de l'objectif 10 fps).

### 9.5 Cache des jobs d'init (`PB_JOB_CACHE`) — expérimental, désactivé par défaut
- Tentative de cache par clé `(fn, w1, w2)` des écritures des ~900 jobs de `t20` (`0x52ef94`).
- 256 entrées capturées (coalescence des écritures contiguës → 1-2 runs/job, 15 Mo lzma),
  replay validé (35/35 hits, 0 miss sur un test court), mais **les écritures dépendent
  de l'état global évolutif** : même `(fn,w1,w2)` produit des sorties différentes selon
  le lot → `UC_ERR_FETCH_UNMAPPED` sur `pc=0x3e8640003e85c000` (valeurs float prises pour PC).
- `PB_JOB_CACHE` reste opt-in (non défini par défaut dans `play_native.cmd`) ; à remplacer
  par un snapshot des plages de tables pures filtrées des pointeurs hôte si l'on veut
  réduire les ~11 min d'init.

### 9.6 Vérification
- `scripts/verify.ps1` : 5/5 (compile, vk coverage 93/93, stub selftest, differential fuzz,
  C harness 3/3 CTest) après nettoyage des variables `HTTPS_PROXY`/`https_proxy` en doublon
  (bug MSBuild de cet environnement, pas du projet).
- V128 TCG (NEON 128 bits natif) toujours bloqué par le segfault Windows TCG vector temps ;
  `choose_vector_type=0` (chemin scalaire) obligatoire. Piste non explorée davantage :
  corriger l'allocateur de temps vecteur dans `qemu/tcg/tcg.c` pourrait doubler/tripler le
  débit NEON, mais risque élevé de déstabiliser le DLL patché fonctionnel.
