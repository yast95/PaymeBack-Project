# NOTES DE DEBUG — Payback 3 natif sur PC (runtime Unicorn ARM64)

> Fichier de passation : tout ce qui a été fait, ce qui marche, ce qui a échoué, et quoi faire ensuite.
> Dernière mise à jour : 2026-12-24 ~17:00 (session terminée, commit `39c1212`).
> Langue : français (utilisateur). Le code/les logs sont en anglais.

---

## ⭐ ÉTAT ACTUEL (2026-12-24 ~17:00) — À LIRE AVANT TOUT

- **Le crash `ROAD_CheckWorldSignature` est RÉSOLU** (section 9.2) : hooks `PB_WAIT_INIT=1` et
  `PB_WAIT_WORLD=1` actifs par défaut dans `runtime/a64runtime.py`. Le paragraphe « Problème actuel »
  de la section 0 ci-dessous est **historique** (décrit l'état du 24 matin), plus d'actualité.
- **Le jeu tourne nativement sans bug sur 30 min** : `.tmp/definitive.log` (hold 1800 s,
  `--autotouch`, capture) → **0 assert, 0 FAULT, 0 UCERR, 0 deadlock**, **~7,2 fps soutenus**
  (8 046 presents sur ~1 115 s de rendu actif), 40 frames réelles capturées
  (`.tmp/finalcaps/vk_0040.bmp` = logo « A » animé + bandes colorées + spinner), 614 input events,
  heap live ~568 Mo / 2 Go. Démarrage jusqu'au rendu actif ~12 min (~685 s d'init des tables).
- **Deux vrais bugs corrigés cette session** : (1) épuisement des slots TLS/stack à `t1561`
  → recycling des `tid` (section 9.3) ; (2) le DLL Unicorn LTCG patché n'était pas chargé
  → `LIBUNICORN_PATH` positionné avant `import unicorn` (section 9.1).
- **Plafond** : ~7 fps et ~12 min d'init sont limités par TCG (~88 % dans `emu_start`, V128/NEON
  128 bits désactivé sur Windows car segfault vector temps). `PB_JOB_CACHE` (cache des jobs d'init)
  est expérimental et **désactivé par défaut** (écritures dépendantes de l'état global, section 9.5).
- **Vérif** : `scripts/verify.ps1` 5/5, CTest 3/3 (nettoyer `HTTPS_PROXY`/`https_proxy` en doublon
  avant, bug MSBuild du sandbox). Commits : `e26079c` + `39c1212`. Arbre git propre.
- **Journal précis de TOUT ce que l'IA a fait dans cette session** → section 10 (à la fin).

---

## 0. Résumé ultra-court (HISTORIQUE — état du 24 matin, avant les sections 8/9/10)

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

---

## 10. Journal EXACT et CHRONOLOGIQUE de tout ce que l'IA a fait (session 2026-12-24 ~15:00–17:00)

> Objectif de l'utilisateur : « trouver le plus de possibilités possible, rechercher et tester
> des moyens pour lancer le jeu nativement entièrement sans bugger, optimiser, jusqu'à ce qu'on
> ait tout fini », puis « note tout dans NOTES_DEBUG_PAYBACK3.md pour que les prochaines IA aient
> une idée de ce que tu as fait, précisément ».
> État de départ : commit `d14c0f8`, arbre propre, sections 0–7 déjà écrites par la session
> précédente, Solution #6 (wait hooks) en place, Solution #7 (cache d'init) non finalisée.
> Interpréteur : `py -3` = `C:\Users\law\AppData\Local\Programs\Python\Python314\python.exe`.
> **Toutes les commandes ci-dessous ont été réellement exécutées** ; fichiers `.tmp/` sont
> non versionnés (diagnostics), sauf mention contraire.

### 10.1 Prise en main et diagnostic de l'état (outils : Bash, Read, ViewImage)
1. `git status --short`, `git log --oneline -5`, inspection de `.tmp/run_local.out` (run 90 s du
   23/12, 41 148 import thunks, 2 frames `.tmp/ncaps/vk_0001..0002.bmp`), `ls` racine/runtime/analysis.
2. Découverte de fichiers récents non mentionnés dans le résumé de compaction :
   `NOTES_DEBUG_PAYBACK3.md` (334 lignes), `CREDITS.txt`, `play_native.exe`, `vk_bridge.obj`,
   `tools/unicorn_local/unicorn.dll`, `runtime/a64runtime.py` (195 Ko), commit `d14c0f8` du 24/12.
3. Lecture intégrale de `NOTES_DEBUG_PAYBACK3.md` (sections 0–7) : compréhension de la Solution #6
   (`PB_WAIT_INIT=1 PB_WAIT_WORLD=1`, hooks `_hook_wait_init` sur `0x3a1788` et `_hook_wait_world`
   sur `0x3a1be0`/`0x3a2204`, actifs par défaut) et de la Solution #7 (`PB_INIT_CACHE` save/load).
4. `grep` sur `a64runtime.py` lignes 520–700 : confirmation des hooks et de `_init_cache_restore`
   (patch `0x50b494` → `ret`, pose `0x4537a644=1`).
5. `.tmp/cache_save.log` (60 s) : **aucune ligne `[CACHE]`** → le hook save à `0x50f340`
   n'avait jamais été atteint (run trop court ; l'init prend ~17 min). `.runtime-data/init_cache.bin`
   absent.

### 10.2 Découverte et correction du DLL Unicorn LTCG (gain ~7 %)
6. `python -c "import unicorn; print(unicorn.__file__)"` + `md5sum` :
   - `tools/pylib/unicorn/lib/unicorn.dll` = 9 598 976 o, md5 `36af9945...` (upstream 2.1.4)
   - site-packages = identique `36af9945...`
   - `tools/unicorn_local/unicorn.dll` = 1 848 320 o, md5 `3146ca30...` (patché LTCG)
   - `tools/unicorn_local/README.txt` indiquait une install dans `C:\Users\Ramzz\...` (profil
     inexistant ici) → **le DLL patché n'était jamais chargé**.
7. `unicorn_py3/unicorn.py` : `LIBUNICORN_PATH` surcharge tout. Test avec
   `LIBUNICORN_PATH=...\tools\unicorn_local` : `Uc(ARM64)` + `mov x0,#1; ret` → `x0=1` OK.
8. **Édition `runtime/a64runtime.py`** (juste après `ROOT = ...`, avant `import unicorn`) :
   ```python
   _local_uc = ROOT / "tools" / "unicorn_local" / "unicorn.dll"
   if _local_uc.is_file() and not os.environ.get("LIBUNICORN_PATH") and \
           os.environ.get("PB_UNICORN_UPSTREAM", "0") not in ("1", "true", "yes"):
       os.environ["LIBUNICORN_PATH"] = str(_local_uc.parent)
   ```
   Vérifié : `uclib._name` = `...\tools\unicorn_local\unicorn.dll`.
9. Micro-bench sur job `0x52ef94` (300 000 instructions) : upstream 12,16 MIPS / patched 13,00 MIPS
   → ~7 % plus rapide.

### 10.3 Reverse-engineering des jobs d'init (pour un cache éventuel)
10. `py -3 runtime/disasm.py 0x4052ef94 50` : dispatcher `ldp x8,x3,[x0]; ldp w1,w2,[x0,#0x10];
    mov x0,x8; br x3`. Donc `[x0]=d0`, `[x0+8]=fn`, `[x0+0x10]=w1`, `[x0+0x14]=w2`.
11. `disasm.py 0x4052c710 700` et `0x4052efa4` : calculs NEON float (`fsub v.2s`, `fmul`, `fdiv`,
    `bl 0x52c558`, `bl 0x52efa4`) — pures tables de lookup, ~1 500 instr/job.
12. Scripts temporaires `.tmp/jobprobe.log`, `.tmp/jobtrace.py`, `.tmp/jobtrace2..4.py`,
    `.tmp/jobd0.py` (monkeypatch `Runtime.__init__` + `UC_HOOK_CODE` sur `0x52ef94`) :
    - `d0` est **constant** = `0xead7fcee8` (`D0 DISTINCT: 1`), `lr=0x4039af9c` (worker `0x39af14`).
    - 8 `fn` distincts × 32 jobs = 256 clés `(fn,w1,w2)` par lot : `0x52c710` (w1 0..31, w2 1..32),
      puis `0x52f604`, `0x5348d0`, `0x534a7c`, `0x537df0`, `0x53834c`, `0x53847c`, `0x53893c`
      (chacun w1=0,32,...,992 / w2=32,64,...,1024).
13. `.tmp/jobwrite.py`, `.tmp/jobwrite2.py` : un hook `UC_HOOK_MEM_WRITE` **global** ralentit
    tellement le démarrage qu'aucun job n'est atteint en 45 s → abandon de l'écriture globale
    au profit d'un hook dynamique installé uniquement pendant un job.
14. Test isolé `0x52c710(x0=0x4457a000, w1=0, w2=1)` : écrit 24 floats (4 × 32 o) à
    `0x4457a278..0x4457a5f4`. Un job réel écrit 192 à 65 536 valeurs (BSS `0x4457..0x44d1`
    + tampons heap `0x509d..0x563c`).

### 10.4 Implémentation de `PB_JOB_CACHE` (expérimental — échec documenté)
15. **Édition `runtime/a64runtime.py`** : ajout de `PB_JOB_CACHE` / `PB_JOB_CACHE_MODE` et des
    méthodes `_hook_job_entry` (sur `0x52ef94`), `_hook_job_exit` (sur `0x39af9c`),
    `_hook_job_write` (hook `UC_HOOK_MEM_WRITE` dynamique sur `[IMAGE_BASE, HEAP_BASE+0x1000_0000)`,
    installé/retiré pendant le job), `_job_cache_flush` (lzma+pickle), coalescence des écritures
    contiguës en runs (`1-2 runs/job`), `import heapq` ajouté plus tard pour le recycling.
16. **Bug corrigé** : `struct.error: 'Q' format requires 0 <= number <= 18446744073709551615`
    (Unicorn passe les writes 8 o en int64 signé) → `struct.pack("<Q", value & 0xFFFF_FFFF_FFFF_FFFF)[:size]`.
17. Runs de validation :
    - `.tmp/jc_test.log` (45 s) : 35 entrées, 243 KiB.
    - `.tmp/jc_test2.log` (hook dynamique) : 35 entrées, démarrage normal (17 threads actifs).
    - `.tmp/jc_loadtest2.log` : **35 hits, 4 misses, 39 entrées**, 0 erreur → replay OK.
    - `.tmp/cache_build.log` : 256 entrées (19 595 KiB), **crash au job #256** sur le `struct.error`
      → corrigé. Conversion de `.runtime-data/job_cache.bin` enRuns coalescés : 15,3 Mo, 1-2 runs/job.
    - `.tmp/jc_full_load1.log` (120 s) : 67 hits, 0 misses, 0 erreur.
    - `.tmp/jc_build_full.log` (hold 1100 s) : monté à 505 entrées, `hits=1332 misses=1029`, puis
      `[FAULT] invalid memory access type=21 addr=0x3e8640003e85c000 ... pc=0x3e8640003e85c000`
      + `[UCERR] Invalid memory fetch` → **conclusion : les écritures dépendent de l'état global
      évolutif**, même `(fn,w1,w2)` donne des sorties différentes selon le lot → cache non fiable.
18. **Édition `play_native.cmd`** : retiré le `PB_JOB_CACHE` par défaut, laissé opt-in avec commentaire.
    `PB_JOB_CACHE` reste dans `a64runtime.py` mais désactivé par défaut.

### 10.5 Découverte et correction du bug réel : épuisement des slots TLS/stack (t1561)
19. `.tmp/clean_long.log` (hold 1500 s, `--show-window`, `--capture-dir .tmp/finalcaps`,
    `PB_CAPTURE_MAX=30`) : 30 frames capturées (`nonzeroPixels` croissant 3 340 → 12 271),
    `[WAITW] waiting for world table (poll #1)`, puis à la fin :
    `[FAULT] invalid memory access type=20 addr=0x2cdfefa0 size=8 ... pc=0x40246ce8 ... in t1561`
    + `[UCERR] Invalid memory write (UC_ERR_WRITE_UNMAPPED) ... in t1561`.
20. `ViewImage .tmp/finalcaps/vk_0002.bmp` puis `vk_0030.bmp` : logo « A » bleu + barre +
    spinner = **le moteur rend bien son UI**, pas un écran noir.
21. Diagnostic `grep` : `new_thread()` (ligne ~1361) fait `tid = next_tid; next_tid += 1`,
    `tls = TLS_BASE + 0x1000 + tid*0x4000` (TLS_SIZE 4 Mo / 16 Ko = 256 slots),
    `sp = STACK_BASE + STACK_SIZE - 0x1000 - tid*THREAD_STACK` (512 Mo / 2 Mo = 256 slots),
    `Thread.exit_sentinel = SENTINEL + 0x100 + tid*8`. Aucun `del self.threads` →
    `next_tid` a atteint 1561 → TLS/stack hors des régions mappées → `UC_ERR_WRITE_UNMAPPED`.
22. **Édition `runtime/a64runtime.py`** (recycling) :
    - `import heapq`
    - `__init__` : `self.free_tids: list[int] = []`, `self.dead_threads: dict[int, Thread] = {}`
    - `new_thread()` : `tid = heapq.heappop(self.free_tids)` si dispo sinon `next_tid` ;
      `self.wr(tls, b"\x00" * 0x4000)` (zeroing TLS du slot recyclé, `except UcError: pass`)
    - `_on_thread_exit()` : `self.threads.pop(t.tid, None)`, `self.dead_threads[t.handle] = t`,
      borné à 4096, `heapq.heappush(self.free_tids, t.tid)` (sauf `tid == 0`)
    - `thread_by_handle()` : `return self.dead_threads.get(handle)` en fallback
23. `py -3 -m py_compile` OK ; `.tmp/recycle_test.log` (hold 40 s) : 0 FAULT/UCERR.

### 10.6 Run définitif de validation (référence pour les prochaines IA)
24. Commande :
    ```
    PB_CAPTURE_MAX=40 py -3 -X jit runtime/a64runtime.py --call all --timeout 2400 \
      --enable-vk-bridge --show-window --autotouch --capture-dir .tmp/finalcaps --hold 1800 \
      > .tmp/definitive.log 2>&1
    ```
    Résultat (30 min) : **0 `[STOP]`/`UCERR`/`FAULT`/assert**, `table init ready after 387 wait(s)`,
    `vkQueuePresentKHR x8046`, `vkCmdDrawIndexed x8044`, ~497 793 `vk*` au total, 40 frames
    `.tmp/finalcaps/vk_0001..0040.bmp`, `input_events=614`, heap live ~567,9 Mo / 2 048 Mo,
    0 import tombé dans le chemin neutre. `ViewImage vk_0040.bmp` : logo « A » animé avec
    bandes colorées, `nonzeroPixels=13056/860784`, `maxChannel=242`, `sumRgb=4168541`.
   ~7,2 fps = 8 046 presents / ~1 115 s de rendu actif (init ~685 s, `vk_calls` saute de
    6 398 à 6 656 à `t=685s`).
25. Analyse `UI` : `grep` top imports → `pthread_mutex_unlock x911797`, `pthread_mutex_lock x893673`,
    `exp2f x160880`, `clock_gettime x114042`, `cos x93754`, `fmodf x80442` (toujours ~88 % TCG,
    ~10 % Python → ajouter des stubs natifs ne changerait pas le fps materiallement).

### 10.7 Vérification, nettoyage et documentation
26. `git checkout HEAD -- analysis/native_runtime.log` : restauration du log de preuve versionné
    écrasé par les runs de test.
27. `scripts/verify.ps1` : d'abord échec étape 5/5 `cmake build failed` → cause réelle
    `MSB6001 ... L'élément a déjà été ajouté. Clé: 'HTTPS_PROXY' / 'https_proxy'` (doublon de
    variables d'env en casse différente, bug MSBuild du sandbox, pas du projet). En nettoyant
    `Env:https_proxy`, `Env:HTTPS_PROXY`, `Env:http_proxy`, `Env:HTTP_PROXY` dans la session :
    **5/5 + CTest 3/3 « all checks passed »**.
28. Investigation V128 TCG (sans compilation) : `.tmp/unicorn-2.1.4/qemu/tcg/tcg-op-gvec.c`
    `choose_vector_type()` contient `/* Local workaround ... */ return 0;` ;
    `.tmp/unicorn-build-ltcg/unicorn.dll` contient aussi le workaround. Confirmé : V128 reste
    bloqué, risque élevé de modifier `qemu/tcg/tcg.c`, non tenté.
29. **Fichiers modifiés au total** : `runtime/a64runtime.py`, `play_native.cmd`, `CHANGELOG.md`
    (section Fixed + Known state), `NOTES_DEBUG_PAYBACK3.md` (sections 8, 9, 10 + en-tête/ÉTAT ACTUEL),
    `analysis/native-runtime.md` (section Speed), `.workbuddy-ai/memory/2026-12-24.md`.
30. **Commits** : `e26079c` « fix(native): recycle thread slots and load patched LTCG Unicorn;
    ~7.2 fps stable » + `39c1212` « docs(memory): log 7.2 fps milestone, thread recycling and
    LTCG DLL ». Arbre git propre à la fin.

### 10.8 Ce qu'il RESTE à faire (pour la prochaine IA, par ordre de valeur)
1. **Réduire les ~11–12 min d'init** : `PB_INIT_CACHE` (snapshot BSS+heap) et `PB_JOB_CACHE`
   échouent car ils restaurent/rejouent des pointeurs hôte ou des écritures dépendantes de
   l'état global. Piste saine : snapshot **des seules plages de tables pures** (`0x4457a278..0x44d11277`
   BSS + tampons heap `0x509d..0x563c`), **filtré des qwords ressemblant à des pointeurs hôte
   Windows** (plage ~`0x000001xx_xxxx_xxxx`), + patch `0x50b494` → `ret` + pose `0x4537a644=1`.
   À valider par un run `load` sans `ROAD_InitPlots` assert.
2. **Dépasser 7 fps** : seule vraie piste = corriger l'allocateur de temps vecteur Windows dans
   `qemu/tcg/tcg.c` pour réactiver V128 (`choose_vector_type` → `TCG_TYPE_V128`) et builder un
   DLL expérimental testé via `LIBUNICORN_PATH` (ne jamais écraser `tools/unicorn_local/unicorn.dll`
   fonctionnel). Gain potentiel 2–3× sur le code NEON, risque élevé.
3. **Contenu du jeu au-delà du logo** : le run de 1 800 s s'arrête pendant l'animation du logo « A »
   (spinner) ; pour voir le menu/jeu il faut un run plus long OU une init accélérée (point 1).
4. **Audio** : OpenSLES `slCreateEngine` renvoie `SL_RESULT_CONTENT_UNSUPPORTED` (jeu silencieux).
5. **Rappel** : ne PAS toucher `analysis/native_runtime.log` (log de preuve versionné) pendant
   les tests ; rediriger les runs vers `.tmp/` et le restaurer par `git checkout HEAD -- ...`.

---

## 11. Journal EXACT et CHRONOLOGIQUE — session du 24 décembre 2026 (suite, après `b726e7c`)

Reprise sur instruction « Continue ce que deepseek fesaient » puis « 请继续执行任务 ». Objectif :
les 5 points restants de 10.8, en Work mode (modification libre des fichiers). Toutes les commandes
ci-dessous ont été réellement lancées ; les résultats sont ceux observés dans `.tmp/`.

### 11.1 Investigations V128 TCG (point 2 de 10.8)
31. Copie source expérimentale `.tmp/unicorn-2.1.4-v128/` (jamais touché
    `tools/unicorn_local/unicorn.dll` fonctionnel). Patchs appliqués :
    - `qemu/tcg/i386/tcg-target.inc.c` : sous `_WIN64`, `ALL_VECTOR_REGS = 0x003f0000u`
      (XMM0–XMM5 seulement ; XMM6–XMM15 sont callee-saved sous Win64 et non sauvegardés par le
      prologue TCG → fault).
    - `qemu/target/arm/cpu.h` : `QEMU_ALIGN(16, uint64_t d[2*ARM_MAX_VQ]);` pour `ARMVectorReg.d`,
      `ARMPredicateReg.p`, `vfp.qc[4]` (sous MSVC `QEMU_ALIGNED(X)` s'expandissait à rien →
      alignement 8 octets au lieu de 16 → `vmovdqa [rbp+0xc08], xmm0` fautif).
    - `qemu/tcg/tcg-op-gvec.c` : suppression du `return 0;` de `choose_vector_type`.
32. Scripts `.tmp/build_unicorn_v128.sh` / `.tmp/rebuild_v128.sh` : nécessitent
    `MSYS_NO_PATHCONV=1` (sinon CMake « MSVC compiler version not detected properly » car MSYS
    convertit `/GS- /O2 ...` en chemins) et
    `C:\Program Files (x86)\Windows Kits\10\bin\10.0.26100.0\x64` dans PATH (pour `rc.exe`).
    Build réussi → `.tmp/unicorn-build-v128/unicorn.dll` (seule la création du symlink post-build
    `unicorn.o` échoue, sans privilège symlink ; sans impact).
33. Harnais VEH `.tmp/v128_crash.c` / `.tmp/v128_crash.out` : avant correctif alignement, capture
    `0xc0000005` sur `vmovdqa [rbp+0xc08], xmm0` ; après, `emu_start err=0`, NEON correct.
34. Benchmarks `.tmp/bench_neon.py`, `.tmp/bench_neon2.py`, `.tmp/v128_jobcheck*.py`,
    `.tmp/jobcount.py` : NEON synthétique scalar 37.12 MIPS vs V128 37.77 MIPS ; sur le vrai mélange
    de jobs, `JOBCOUNT 38` (scalar) vs `JOBCOUNT 37` (V128) en 50 s ; SHA du 1er job identique
    (`21c2c8ab730b6253`). **Conclusion : bug V128 Windows corrigé expérimentalement mais AUCUN
    gain de fps → DLL V128 non promue, `tools/unicorn_local/unicorn.dll` (scalar LTCG) reste défaut.**

### 11.2 Audio OpenSLES + WinMM waveOut (point 4 de 10.8)
35. Téléchargement des en-têtes AOSP réels `.tmp/OpenSLES.h` et `.tmp/OpenSLES_Android.h`
    (`android.googlesource.com/platform/frameworks/wilhelm/+/refs/heads/main/include/SLES/...?format=TEXT`)
    pour corriger l'ordre exact des vtables : `SLEngineItf_` 15 slots (`CreateAudioPlayer`=2,
    `CreateOutputMix`=7), `SLPlayItf_` (`GetDuration` avant `GetPosition`), buffer queue 4 slots,
    Android config 4 slots.
36. `runtime/a64runtime.py` : ajout du modèle d'objets OpenSLES complet (`self.sl_counts`,
    `_sl_ready`, `_sl_play_state`, `_SL_OBJECT_VTABLE`, `_SL_ENGINE_VTABLE`, `_SL_PLAY_VTABLE`,
    `_SL_QUEUE_VTABLE`, `_SL_CONFIG_VTABLE`, `setup_opensles()`, `_sl_new()`,
    `_h_sl_create_engine()`, `_h_sl()`). Les `SL_IID_*` sont des **variables pointeur** : le guest
    charge la valeur stockée à l'adresse du symbole → le runtime écrit 4 IDs non nuls distincts et
    les associe par `{addr, val}`. `_hook_thunk()` route `kind=="sl"` vers `_h_sl()`, `_h_import()`
    route `slCreateEngine`.
37. Ajout du backend audio WinMM `_WAVEFORMATEX`, `_WAVEHDR`, `_sl_audio_open(rate=48000, ch=2,
    bits=16)`, `_sl_audio_enqueue(buf, size)`, `_sl_audio_state_change(state)` et `_tick_audio()`
    appelé à chaque itération de `_pump_loop()` : recycle les `WAVEHDR` `WHDR_DONE`, unprepare, et
    déclenche le callback `Queue.RegisterCallback` (`0x40114010`) via `new_thread(cb,
    arg=_sl_qitf)` avec `t.regs[1]=_sl_qctx` → `Queue.Enqueue` continue.
38. Erreurs corrigées : `GetInterface(iid=0x0)` (adresses `SL_IID_*` à zéro → IDs non nuls) ;
    fault `0x40114284` (vtable devinée → ordre AOSP réel) ; `QueryNumSupportedInterfaces`
    renvoyait 0 sans écrire le compte → déréférencement nul (écrit `0` dans `a1`).
39. Validation `.tmp/sles_audio_test.log` (45 s) : `[SLES] waveOutOpen OK: 48000 Hz, 2 ch, 16 bit`,
    `Queue.Enqueue #100`, `SetPlayState(3/2/3)`, 0 FAULT/UCERR. **Audio réel fonctionnel** (point 4
    résolu).

### 11.3 Snapshot d'init `PBS3` (point 1 de 10.8)
40. Itérations `PB_INIT_CACHE` :
    - `PBS2` (BSS+heap complet, flux zlib, filtrage numpy des qwords « pointeur hôte »
      `[1<<40, 1<<48)`) → **échec au load** : `[STOP] __assert2 ... AGAPI.c line=3741
      AGAPI_FreeTexture expr='s_textureValid[tex]'` (restaurait trop d'état tardif : textures /
      Vulkan / moteur).
    - `PBS3` (table-only) : ne capture que les **pages guest 4 KiB écrites par les jobs d'init**
      via hooks sur `0x52ef94` (dispatcher) → `0x39af9c` (retour worker) et
      `_hook_tbl_write()` (filtre adresses IMAGE_BASE..HEAP_BASE+0x1000_0000, exclut stacks).
      `_hook_cache_save()` écrit magic `PBS3`, état allocateur (`_init_cache_alloc_state()`),
      runs de pages contigus, zlib niveau 1. `_init_cache_restore()` restaure l'allocateur + pages,
      patch `0x50b494` → `ret`, pose `0x4537a644=1`.
    - Application différée via `_hook_cache_apply()` sur `0x50b494` (entrée du thread d'init t20) :
      appliquer un snapshot tardif au démarrage du processus cassait `JNI_OnLoad`/`RegisterNatives`
      (moteur silencieux) ; différer à `0x50b494` préserve l'état frais du démarrage.
41. Sauvegarde `.tmp/snap_save3.log` : `[CACHE] saved init table snapshot to
    .runtime-data\init_snap.bin (20.5 MB compressed from 30.3 MB in 8 runs, 7.4s)`,
    `[WAIT] table init ready after 497 wait(s)`, hold 900 s sans `[STOP]`.
    Fichier `.runtime-data/init_snap.bin` = 21 455 083 octets (gitignore `.runtime-data/`).
42. **Validation LOAD (réussite)** :
    ```
    PB_INIT_CACHE=".runtime-data/init_snap.bin" PB_INIT_CACHE_MODE=load \
      py -3 -X jit runtime/a64runtime.py --call all --timeout 1500 \
      --enable-vk-bridge --hold 150 > .tmp/snap_load_pbs3.log 2>&1
    ```
    Résultat : `[CACHE] restored init table snapshot from .runtime-data\init_snap.bin (0.2s,
    30.3 MB in 8 runs); t20 skipped, flag set`, `[WAIT] table init ready after 0 wait(s)`,
    **0 `[STOP]`/`__assert2`/`FAULT`/`UCERR`/ROAD_InitPlots/AGAPI_FreeTexture**,
    `vkQueuePresentKHR x973`, `RegisterNatives x23`, `Queue.Enqueue #1200`, 0 import neutre.
    **Le démarrage ~11–12 min passe à ~0.2 s de restore ; fps soutenu inchangé (~7 fps, TCG-bound).**
    Note : le logger écrit `[CACHE]` dans `analysis/native_runtime.log` et une partie sur stdout.
43. Test de stabilité long **confirmé** (`.tmp/snap_load_pbs3_long.log`, hold 1202.8 s,
    `PB_CAPTURE_MAX=60`, `.tmp/pbs3_caps/`) : **0 `[STOP]`/`__assert2`/`FAULT`/`UCERR`** sur 20 min,
    `vkQueuePresentKHR x10470` (~8,7 fps soutenu, > 7,2 fps baseline), `vkCmdDrawIndexed x10468`,
    `Queue.Enqueue #11700`, `RegisterNatives x23`, 0 import neutre, heap live 594 Mo / 2 048 Mo,
    `ASTC->RGBA8 images substituted=49; blocks decoded=5 345 433`, 60 frames `.tmp/pbs3_caps/vk_0001..0060.bmp`
    montrant le logo « A » animé + spinner (parité visuelle avec baseline, `vk_0060.bmp` vérifié).
    Analyse progression : 336 assets distincts / 50 `.amct` ouverts sur 107 présents dans
    `extracted/assets` → le jeu **progresse lentement dans le chargement des textures** (goulot TCG
    sur le décodage ASTC), il n'est pas bloqué ; d'où un run plus long pour atteindre le menu.

### 11.4 Launcher, vérification, nettoyage
44. `play_native.cmd` : auto-active `PB_INIT_CACHE` si `.runtime-data/init_snap.bin` existe ;
    `PB_NO_INIT_CACHE=1` force un init à froid complet ; `PB_INIT_CACHE_MODE=save` régénère le
    snapshot. `PB_JOB_CACHE` reste opt-in désactivé (échec long runs, état-dépendant).
45. `scripts/verify.ps1` : **5/5 + CTest 3/3** après nettoyage des variables d'env en doublon de
    casse (`Remove-Item Env:https_proxy, Env:HTTPS_PROXY, Env:http_proxy, Env:HTTP_PROXY`).
46. Ajout d'options de diagnostic non invasives :
    - `runtime/a64runtime.py` : `--log FILE` (par défaut `analysis/native_runtime.log`) pour
      rediriger le log des runs expérimentaux et préserver le log de preuve versionné.
    - `runtime/vk_bridge/vk_bridge.cpp` : `PB_CAPTURE_START` (ignorer les N premiers presents) et
      `PB_CAPTURE_STRIDE` (échantillonner 1 frame sur N) en plus de `PB_CAPTURE_MAX`, pour capturer
      des frames réparties sur toute la durée d'un long run. Compteur `present_idx` séparé de
      `capture_count` (bug initial corrigé : stride bloquait à 1 frame). `vk_bridge.dll` rebuild
      via MSVC (`INCLUDE`/`LIB` explicites, SDK `10.0.26100.0`) → vérifié `vk_0001..0003.bmp`
      avec `PB_CAPTURE_STRIDE=30`.
47. Run long de progression du contenu **terminé** (`.tmp/content_progress.log`, `--hold 2400`,
    `--autotouch`, `PB_CAPTURE_START=8000 PB_CAPTURE_STRIDE=800 PB_CAPTURE_MAX=20`) : **0 `[STOP]`/
    `__assert2`/`FAULT`/`UCERR`** sur 40 min, `vkQueuePresentKHR x30521` (~12,7 fps),
    `Queue.Enqueue #32400`, `RegisterNatives x23`, 0 import neutre, heap live 507,8 Mo,
    20 frames `.tmp/content_caps/vk_0001..0020.bmp` : le logo animé « PAY A K I » (lettres qui
    apparaissent une à une) + spinner en bas à droite, **pas de menu/jeu** même après 40 min.
    Tous les `.amct` de textures de base (50/107) et 336 assets distincts chargés ; les 57 `.amct`
    restants sont `Caustics*.amct`/`Sample*.amct` (spécifiques au monde), et 214 assets `NOT FOUND`
    sont `Data/Speech/*.ama` (optionnels) + 3 `.spv` absents de `extracted/assets`.
51. **Découverte clé sur le blocage du splash** : le jeu appelle en boucle les méthodes Java
    `GMS_isSignedIn()Z`, `ANDROID_isUK()Z`, `ANDROID_GetAdViewed()I` via `CallBooleanMethodV`/
    `CallIntMethodV` qui renvoient tous `0` (neutral). Ajout d'un override opt-in
    `PB_JAVA_RET="GMS_isSignedIn=1,..."` (désactivé par défaut) dans `_h_jni`. Avec
    `GMS_isSignedIn=1`, **le jeu passe en écriture de sauvegarde réelle** : `Backup.sav` et
    `Payback.ini` (41 472 octets, chiffrés) écrits 309× en 240 s vs 0× sans l'override
    (`.tmp/java_ret_test.log`). **Test long 900 s terminé** (`.tmp/java_ret_long.log`) :
    0 `[STOP]`/`FAULT`/`UCERR`, `vkQueuePresentKHR x5433`, 5433 écritures `Backup.sav`,
    9 frames `.tmp/java_ret_long_caps/vk_0001..0009.bmp` = toujours le logo animé « PAY A K I »
    + spinner, **pas de menu**. Conclusion : `GMS_isSignedIn=1` déclenche l'écriture périodique
    de la sauvegarde (1×/frame) mais ne lève pas le blocage du splash ; le gate du spinner est
    ailleurs (probablement un service en ligne / état de compte indisponible hors ligne).
    `PB_JAVA_RET` reste un diagnostic opt-in désactivé par défaut.
48. `analysis/native_runtime.log` écrasé par les runs → restauré par
    `git checkout HEAD -- analysis/native_runtime.log` avant commit. Fichiers stray `t.obj`,
    `v128_crash.obj` supprimés.
49. **Fichiers modifiés cette session** : `runtime/a64runtime.py`, `runtime/vk_bridge/vk_bridge.cpp`,
    `play_native.cmd`, `CHANGELOG.md`, `analysis/native-runtime.md`, `NOTES_DEBUG_PAYBACK3.md`
    (+ restauration `analysis/native_runtime.log`). Snapshot `.runtime-data/init_snap.bin` local
    (gitignore), `vk_bridge.dll` rebuild (gitignore).
50. **Points 10.8 mis à jour** : #1 résolu (snapshot `PBS3` validé), #2 investigué et clos sans gain
    (V128 corrigé mais pas promu), #4 résolu (audio OpenSLES+WinMM), #3 toujours ouvert (contenu au-delà
    du logo « A » : chargement lent des textures en cours, run 2400 s en cours), #5 appliqué (`--log`).

### 11.5 Ce qu'il RESTE à faire (état courant)
1. Confirmer le run long `PBS3` 1200 s : **FAIT** (0 assert/fault, 10470 presents ~8,7 fps,
   audio #11700, 60 frames logo « A »).
2. Run long `--hold 2400 --autotouch` : **FAIT** (0 assert/fault, 30521 presents ~12,7 fps,
   audio #32400, 20 frames tardives = logo « PAY A K I » + spinner, toujours pas de menu).
3. Point 3 (contenu au-delà du splash) : **toujours ouvert**. `PB_JAVA_RET="GMS_isSignedIn=1"`
   (commité, opt-in) débloque l'écriture de `Backup.sav`/`Payback.ini` mais le splash reste
   affiché après 900 s. Piste suivante : identifier le flag global « frontend prêt » qui garde
   le spinner (probablement lié aux services en ligne / au compte, voir `AGENTS.md` offline-only).
4. Commit `d7a1cbc` « feat(native): PBS3 init snapshot, OpenSLES+WinMM audio, capture/log
   diagnostics » + commit suivant `PB_JAVA_RET` opt-in (5/5 + CTest 3/3,
   `analysis/native_runtime.log` restauré).

### 11.6 Session 2026-12-26 — monde généré, signature ROAD validée, crash streaming

52. **Chaîne de déblocage complète (run `run6`, `.tmp/run6.log`)** : init tables `0x50b494` (~549-550
    polls) → `t23` (0x39b918) termine sa chaîne (dont `TERRAIN_TreeImpInit`, OK depuis `lroundf`) et
    pose `ack 0x449205a=1` → `t27` (thread monde 0x3d28cc) dépasse l'attente d'ack (0x3d2928) et
    entre dans `0x4a2144` (génération monde). Table monde `0x45607c8` remplie par phases :
    15689 → 31129 → 43032 → 55147 (0xD76B), puis passes restantes → `f4 [0x4560758] = 0x126b`,
    marqueur final `[0x44920a4] = 0x3f7fbe77` (écrit à `0x3d2970`), tous les probes `0x3d2954/58/5c/60/70`,
    `0x4549a4`, `0x3fec50`, `0x1bda18`, `0x209794` touchés. **`ROAD_CheckWorldSignature` (0x479cdc)
    PASSE** (count/f2/f3/f4/hash FNV-1a tous conformes) ; `t1` écrit `Backup.sav` + `Payback.ini`
    puis continue le chargement.
53. **Bug corrigé : libération prématurée de `PB_WAIT_WORLD`**. L'ancien hook relâchait `t1` dès
    `count==0xD76B`, mais le thread monde travaille encore après (passes d'ajout de points `f4`,
    `0x187138`, `0x4549a4`, `0x3fec50`, `0x1bda18`, `0x209794`). D'où l'assert Road.cpp:2533
    (f4=0xac au lieu de 0x126b + hash faux). `_hook_wait_world` attend maintenant
    `count==0xD76B` ET `[0x44920a4]==0x3f7fbe77` (env `PB_WAIT_WORLD_COUNT_ONLY=1` pour l'ancien
    comportement) ; les polls loggent `f4` et `marker`. Le slot 0x44920a4 contient un float
    transitoire pendant la génération, le marqueur 0x3f7fbe77 n'est écrit qu'à la toute fin.
54. **Optimisation qsort (gain majeur ~15x)** : l'ancien shim créait un thread guest par comparaison
    (~0,6-0,9 ms/comparaison, 247k threads/comparaisons et ~50 min perdues dans `run4`, logs
    `qsort exited` à chaque comparaison). Désormais :
    - un thread comparateur réutilisé par tri (`_qsort_advance` renvoie bool « keep »,
      `_on_thread_exit` renvoie True si `on_exit` réarme le thread et ne recycle pas tid/stack/TLS,
      pas de log d'exit) ;
    - fast path `Thread.live_ctx` : le contexte du comparateur reste vivant dans Unicorn,
      `_restore_for_slice` ne réécrit que x0/x1/sp/lr/tpidr (au lieu de 68 reg_read/reg_write par
      comparaison).
    Test autonome `.tmp/test_qsort_reuse.py` (Runtime load_lib=False, comparateur aarch64 4 ins) :
    tailles 1..1500, doublons, 30 tris répétés, 0 thread fuité. Bench : n=3000 15,7 s → 1,03 s ;
    n=20000 en 9,7 s (~35 µs/comparaison).
55. **Nouveau crash après la signature (run6, hold ~3619 s)** : `t1` signale la condvar des workers
    streaming `cv=0x44d972a8` → `t18` (worker 0x50f420) exécute `0x4ef2a4` → `0x4ce05c` avec
    `x20=x4=0` → `[FAULT] invalid memory access type=19 addr=0xa54d size=1 pc=0x404cfaac
    lr=0x404cf558` (ELF 0x4cfaac). `0x4ce05c` indexe une table 512×512 octets via
    `x20` ; l'appelant `0x4fd430` fait `x4 = ([0x537a838] ? [0x537a838] : [0x537a760])` et les
    deux pointeurs (struct 0x537a640 +0x120 / +0x1f8) sont NULL. Au moment du crash `t23` était
    encore dans sa chaîne de tris `0x14601c/0x146128` (comparateur 0x1462dc, n=2966/1593/674/536…),
    donc probablement **course** : le job streaming part avant que la table/le sous-système
    (généré par t23 ou par une étape de chargement) soit prêt. Piste suivante : instrumenter
    `[0x537a760]/[0x537a838]` dans LOADPROBE et attendre leur initialisation avant de laisser
    `t1` déclencher le streaming (ou attendre la fin de la chaîne t23).
56. **Dump REGS** : `UC_ARM64_REG_X29` n'existe pas dans les constantes unicorn importées
    (`NameError` dans le dump de faute) → remplacé par `UC_ARM64_REG_FP` (alias x29).
57. `verify.ps1 -Python "py.exe"` : 5/5 + CTest 3/3 OK après ces changements.

### 11.7 Session 2026-12-26 — profileur ordonnanceur, cache de jobs versionné, watch dynamique

58. **Profileur opt-in sur `main`** (`--profile` / `PB_PROFILE=1`, commit `65688b4`) :
    - aucune hook `UC_HOOK_CODE` par instruction (tuerait TCG) ; échantillonnage PC aux
      frontières de tranches, aux appels de thunks (LR appelant) et, en option diagnostique,
      par timeout `emu_start` ;
    - temps d'émulation par thread guest, attentes `blocked` comptées à part par `wait_kind`
      (`cond`, `mutex`, `sem`, `join`, `sleep`, `poll_init`, `poll_world`, `idle`, `looper`…),
      boucles d'attente (spin-wait) identifiées par tranches courtes qui rendent la main et
      reprennent au même PC, comptées séparément par thread et par PC ;
    - **deux rapports séparés** : `prof_loading.txt` (début → marqueur monde
      `[0x44920a4]==0x3f7fbe77`), puis `prof_render.txt` (monde construit → fin) ;
      si le marqueur n'est jamais atteint, `prof_render.txt` indique explicitement « not reached » ;
    - FPS calculé depuis `vkQueuePresentKHR` du bridge, coût du profileur mesuré par
      `perf_counter()` autour de chaque instrumentation (et affiché en % du wall) ;
    - sortie also dans le log `[PROF]` et dans `.runtime-data/profile/` (ou `PB_PROFILE_DIR`).
59. **Piège `emu_start(timeout=...)`** : avec `--profile-preempt` / `PB_PROF_PREEMPT=1`
    (`sample_us=50000`), le guest dévie dès l'init Vulkan : second `vkCreateInstance` avec
    `x0=0` au même LR `0x4017aa10`, puis 2 appels `vk*` au lieu de 4838 à t=10 s
    (`.tmp/prof_run1.log`). Sans preemption, `.tmp/prof_nopreempt.log` reproduit exactement
    `run6` (4838 `vk*` à t=10 s, 6319 à t=20 s). **Conclusion : ne jamais utiliser de timeout
    fini sur `emu_start` avec ce build Unicorn LTCG patché** ; preemption désormais opt-in
    et désactivée par défaut (`PB_PROF_PREEMPT=0`).
60. **Mesure réelle (90 s, `.tmp/prof_nopreempt/`)** : `wall=92.60 s`, `guest=91.70 s`,
    `host=0.89 s`, **overhead profileur = 0.297 s (0,320 %, 61889 appels)**,
    1269 tranches, 60619 échantillons PC (53866 productifs / 6753 spin),
    `FPS=0.022` (2 presents, splash/chargement). Attentes dominantes : `cond` 1675 s,
    `mutex` 528 s, `idle` 90 s, `sem` 75 s, `join` 61 s, `poll_init` 34,6 s (sommes
    concurrentes sur ~20 threads). Spin-wait : 2,54 s dont 1,91 s sur `thunk yield:memset`.
    Threads les plus actifs : `t36` 14,04 s, `t34` 13,43 s, `t1` 11,36 s, `t33` 10,75 s.
61. **Cache disque de jobs versionné** (commit `5e04352`, opt-in `PB_JOB_CACHE=<bin>`,
    `PB_JOB_CACHE_MODE=save|load`) :
    - clé `(lib_sha256[:16]:xapk_sha256[:16], fn, w1, w2)` (`aa582aeff66305d4:6E94061FD1D3874B`
      pour la bibliothèque locale) ; format v2 `("PB_JOB_CACHE_V2", dict)`, les entrées
      d'ancien format ou d'une autre version sont rejetées ;
    - **vérification contre un calcul normal** : à la première utilisation de chaque entrée
      chargée, le job est exécuté normalement et ses écritures capturées sont comparées
      aux runs mis en cache ; en cas d'égalité l'entrée devient « verified » (replay direct
      ensuite), en cas d'écart l'entrée est remplacée par le calcul frais et reste non
      vérifiée ; contrôle périodique de dérive `PB_JOB_CACHE_VERIFY_EVERY=64` ;
      `PB_JOB_CACHE_VERIFY=0` pour désactiver (diagnostic uniquement) ;
    - test unitaire `.tmp/test_jobcache.py` : rejet version obsolète, vérification 1re
      utilisation, replay après vérification, détection de divergence + remplacement,
      flush v2 — OK. Désactivé par défaut.
62. **Watch dynamique des pointeurs du crash** : `PB_WATCH_TABLE=1` installe un hook
    `UC_HOOK_MEM_WRITE` étroit sur `[0x537a740, 0x537a840)` et loggue `[TWATCH]` avec
    backtrace guest pour toute écriture touchant `0x537a760` ou `0x537a838`.
    Mesure : `PB_WATCH_TABLE=1` dès le démarrage ralentit l'init ~1,8x (poll #30 à t=234 s au lieu
    de t=129 s dans `run6`) car tout hook mem-write désactive les optimisations TCG ; mode
    `PB_WATCH_TABLE=late` ajouté pour n'installer le watch qu'au marqueur monde (après le rapport
    `loading`), évitant de pénaliser le chargement.
    Analyse statique complémentaire (`.tmp/scan_writers.py`, 1 502 628 instructions) :
    seul écrivain direct trouvé = `0x503714` (`str x8,[x20,#0x158]`, `x20=0x537a6e0`),
    précédé de `ldr x8,[0x537a760]` et, si NULL, de l'appel `0x402e57a4` qui charge
    `'Data/Additional/TerrainDetail.dat'` ; aucune écriture directe trouvée pour
    `0x537a760` → pointeur probablement écrit via une adresse calculée ou un pointeur
    transmis à une fonction. Le run instrumenté `.tmp/prof_run2.log` (avec `PB_WATCH_TABLE=1`)
    doit trancher dynamiquement.
63. `verify.ps1 -Python "py.exe"` : 5/5 + CTest 3/3 OK après `5e04352`.
64. **Analyse statique affinée des écrivains de `[0x537a760]` / `[0x537a838]`**
    (`.tmp/scan_writers2.py`, propagation de constantes par fenêtre glissante de 4 Kio,
    1 502 628 instructions) : le premier scanner réinitialisait son état à chaque branche
    et manquait les stores dont le registre de base était calculé dans un autre bloc.
    Résultat filtré par désassemblage :
    - `[0x537a838]` a **deux** écrivains réels : `0x503714` (`str x8,[x20,#0x158]`,
      `x20=0x537a6e0`, stocke `[0x537a760]` ou le résultat du chargement de
      `'Data/Additional/TerrainDetail.dat'` via `0x2e57a4`) et `0x5047e0`
      (`stp xzr,xzr,[x19,#0x118]`, `x19=0x537a720` → **remet à zéro** `[0x537a838]`
      et `[0x537a840]` dans le chemin d'erreur/cleanup issu de `0x5036d0`, `w9==1`) ;
    - les 12 seuls sites calculant une adresse dans `[0x537a6e0..0x537a840]`
      (`0x4c18f4`, `0x4c3c28`, `0x4fd3c0`, `0x4fea1c`, `0x4fea64`, `0x503708`,
      `0x504270`, `0x50476c`, `0x5047b4`, `0x5047e8`, `0x504914`, `0x52695c`)
      n'écrivent **jamais** directement `[0x537a760]` ; les autres hits du scan
      (`0x4c1290`, `0x4d7034`, `0x4ed434`, `0x4fc6bc`, `0x505c58`, `0x506244`,
      `0x506b34`) sont des faux positifs (pointeurs dynamiques / pile) ;
    - `0x4fd3c0..0x4fd430` lit `[0x537a760]` (`x8`) et `[0x537a838]` (`x9`),
      puis `cmp x9,#0 ; csel x4,x8,x9,eq` avant `bl 0x4ce05c` : si `[0x537a838]`
      est NULL, `x4 = [0x537a760]` (NULL dans `run6` → fault `0x4ce05c`).
    - Conclusion : `[0x537a760]` n'est pas écrit par une instruction adressée
      statiquement dans `.text` ; l'init doit passer par une adresse dérivée ou un
      pointeur transmis. Le watch dynamique `PB_WATCH_TABLE=late` reste la preuve
      définitive ; aucune attente n'a été ajoutée (course non prouvée).
65. `verify.ps1 -Python "py.exe"` : 5/5 + CTest 3/3 OK après `0e34e62`.
66. **Run profilé long (1 h, `.tmp/prof_final.log`, `.tmp/prof_final/prof_loading.txt`)** :
    `PB_LOAD_PROBE=1 PB_WAITGRAPH=0 PB_WATCH_TABLE=late ... --hold 3600 --profile`.
    `wall_s=3941.88`, `guest_s=3381.39`, `host_s=560.50`, **`FPS=0.323`
    (1274 `vkQueuePresentKHR`)**, overhead profileur `180.131 s (4,570 %, 38 506 719 appels)`,
    `slices=469729`, `pc_samples=38036989` (18 439 287 productifs / 19 597 702 spin).
    Le marqueur monde `0x3f7fbe77` **n'est toujours pas atteint** en 1 h (`count=55147`,
    `f4=0xac`, `marker=0x3f60c49c`, `poll #2340`) : `PB_WATCH_TABLE=late` ne s'est donc
    jamais armé, aucun `[TWATCH]` ni `[FAULT]`, `prof_render.txt` = « not reached ».
    Attentes (sommes sur threads) : `cond` 105 243 s, `mutex` 4909 s, `idle` 3093 s,
    `sem` 2696 s, `poll_world` 2549 s, `qsort` 2412 s, `join` 1417 s, `poll_init` 923 s.
    Spin-wait `1168.23 s` dont **924,95 s sur `thunk import:pthread_getspecific`**,
    118,73 s `yield:memcpy`, 60,63 s `yield:memset`.
    Threads les plus actifs : `t27` 544,95 s, `t17` 426,05 s, `t3` 384,18 s,
    `t41` 288,85 s, `t40` 247,79 s, `t33` 217,06 s, `t16` 181,66 s.
    **Découverte majeure** : `__emutls_get_address+0x30` (`0x5b19e4`, retour de
    `bl #0x5bb030` → `pthread_getspecific`) concentre **10 411 481 échantillons PC
    productifs (56 %)** et **24 835 614 appels de thunk** (`pthread_getspecific`),
    loin devant `malloc` (1,26 M), `free` (4,95 M), `realloc` (3,20 M) et `cos` (1,04 M).
67. **Optimisation TLS native** (branche `perf/tls-native`, commit `30e8681`) :
    - `__emutls_get_address` (exporté par la bibliothèque à `0x5b19b4`, taille 492) lit
      la clé TLS globale `[0x537e3cc]` puis appelle `pthread_getspecific` via le GOT ;
      `pthread_key_create` distribue des clés 16 bits multiples de 8 (`next_token & 0xFFFF`) ;
    - nouveau stub AArch64 `pthread_getspecific` dans `runtime/arm64_stubs.py` : table
      `SPECIFIC_BASE = NATIVE_BASE + NATIVE_SIZE = 0x11010000` (64 Kio = 8192 x 8),
      index `(key & 0xFFFF) >> 3`, garde de yield coopératif toute les 512 entrées,
      slow-path vers le thunk Python pour les clés atypiques (non alignées) ;
      `pthread_setspecific` écrit à la fois dans `cur.specific` et dans la table invité,
      et `_on_thread_exit` remet à zéro les slots du thread avant recyclage du tid ;
    - `tools/native_stubs_selftest.py` mis à jour (jeu par défaut + test fonctionnel du
      stub natif sans passage par le thunk Python) ; `verify.ps1` 5/5 + CTest 3/3 OK ;
    - bench 90 s `.tmp/tls_bench.log` / `.tmp/tls_bench/prof_loading.txt` :
      `pthread_getspecific` disparaît totalement des thunks appelés (36 175 au lieu de
      40 324), le spin-wait associé disparaît, overhead profileur `0,320 % → 0,189 %`,
      progression Vulkan à t=10 s / t=20 s équivalente à la baseline (`4716/6280`
      vs `4838/6319` appels `vk*`) → aucune régression fonctionnelle.
68. **Comparaison des paliers `inCIh2` vs `zKerny`** (`.tmp/milestones.py`, temps
    `[HOLD] t=` approximatifs à 10 s près) :

    | Palier | `inCIh2` (`prof_final.log`, `0e34e62`) | `zKerny` (`prof_v2.log`, `e9280f4`) | `run6` |
    |---|---|---|---|
    | `count=15689` | t=1973 s (poll #860) | non atteint | t=1940 s (#700) |
    | `count=31129` | t=2474 s (poll #1320) | non atteint | t=2370 s (#1100) |
    | `count=43032` | t=2906 s (poll #1720) | non atteint | t=2711 s (#1420) |
    | `count=55147` | t=3419 s (poll #2180) | non atteint | t=3101 s (#1780) |
    | marqueur `0x3f7fbe77` | non atteint | non atteint | t=3615 s (#2260) |

    `zKerny` a **crashé tôt** à `t=1505 s` (`wcnt=0`, poll #340, `FPS=1,191`
    / 2042 presents) : `[FAULT] invalid memory access type=19 addr=0x38 size=4
    pc=0x404beddc (GameActivity_onCreate+0x9a22c) lr=0x404c0864` dans `t27`.
    Cause racine : le stub natif `pthread_getspecific` lisait une **table globale
    unique** partagée par tous les threads invités ; les valeurs TLS d'un thread
    écrasaient celles d'un autre. `pthread_key_delete` ne remettait pas non plus
    le slot à zéro (échec de `.tmp/test_tls_key_delete.py` : clé `0x1008` après
    delete → `0xcafebabe`).
69. **Correctif TLS** (commit `f4555fb`) : table de 64 Kio **par thread** à
    `SPECIFIC_BASE + tid * 0x10000`, pointeur stocké dans le bloc TLS du thread
    à `TLS_SPECIFIC_PTR_OFF=0x3F00` et initialisé dans `setup_regs` / `new_thread` ;
    le stub natif fait `mrs x9, tpidr_el0 ; ldr x9, [x9, #0x3f00] ; ldr x0, [x9, x8]`.
    `pthread_key_delete` vide le slot sur tous les threads vivants, et
    `_specific_slot(t, key)` prend désormais le thread en argument.
    Tests : `tools/native_stubs_selftest.py` (isolation inter-thread via
    `tpidr_el0`), `.tmp/test_tls_key_delete.py` (delete/recreate, isolation,
    cleanup à la sortie de thread) et `verify.ps1` 5/5 + CTest 3/3 OK.
70. **Mesure propre sans watch ni profileur après correctif TLS** (`.tmp/clean_v3.log`,
    tâche `4WaeCO`, `main` @ `171b051`) :
    `py -3 runtime/a64runtime.py --call all --timeout 3600 --enable-vk-bridge
    --show-window --autotouch --hold 3600 --log .tmp/clean_v3.log`.
    Durée 58m03s, **0 `[FAULT]`**, 0 `[UNIMPL]`, 12 012 486 thunks (dont
    `pthread_getspecific` absent du top, contre 27 373 255 dans `run6`),
    145 249 appels `vk*` via le bridge, 2030 `vkQueuePresentKHR`.
    Paliers (`.tmp/milestones.py`, `[HOLD] t=` à 10 s près) :

    | Palier | `inCIh2` | `zKerny` | `run6` | `clean_v3` |
    |---|---|---|---|---|
    | `count=15689` | t=1973 s (#860) | non atteint | t=1940 s (#700) | **t=1817 s (#620)** |
    | `count=31129` | t=2474 s (#1320) | non atteint | t=2370 s (#1100) | **t=2197 s (#980)** |
    | `count=43032` | t=2906 s (#1720) | non atteint | t=2711 s (#1420) | **t=2518 s (#1280)** |
    | `count=55147` | t=3419 s (#2180) | non atteint | t=3101 s (#1780) | **t=3029 s (#1740)** |
    | marqueur `0x3f7fbe77` | non atteint | non atteint | t=3615 s (#2260) | **t=3471 s (#2160)** |

    Gain ~2–7 % sur `run6` (sans stubs TLS natifs) et ~4–12 % sur `inCIh2`
    (profilé). Le correctif TLS par thread est validé : aucune régression,
    `pthread_getspecific` a disparu du chemin chaud.
    **Mais le crash post-signature est reproductible de façon déterministe**
    (donc pas une course TLS) : juste après `[WAITW] world table ready
    (count=55147, ptr=0x545c6c40, f4=0x126b, marker=0x3f7fbe77)` et
    `pthread_cond_signal(cv=0x44d972a8) woke 1 thread(s)`, `t18` fault :
    `[FAULT] invalid memory access type=19 addr=0xa54d size=1 value=0x0
    pc=0x404cfaac lr=0x404cf558` avec `x20=0x0 x4=0x0 x8=0xa400 x9=0x14d`
    — registres **identiques** à `run6` (seul `x3/x23` diffère : `0x5002c40e`
    vs `0x5002b48e`).
71. **Chaîne d'appel exacte du crash post-signature** (désassemblage de
    `extracted/arm64/lib/arm64-v8a/libpayback3.so`, `IMAGE_BASE=0x40000000`) :
    - `0x4cdf00` : `ldr x4, [x9, #0x760]` (`x9=0x537a000` → `[0x537a760]`),
      `bl #0x4ce05c` ;
    - `0x4fd418` : `ldr x9, [x8, #0xd8]` (`[0x537a0d8]`), `0x4fd41c` :
      `ldr x8, [x8]` (`[0x537a000]`), `0x4fd428` : `cmp x9,#0`,
      `0x4fd42c` : `csel x4, x8, x9, eq`, `bl #0x4ce05c` ;
    - `0x4ce05c` : énorme fonction de calcul (> 0x1900 octets) qui fait
      `0x4ce11c: mov x20, x4` puis contient le bloc `0x404cfa08..0x4cfd..`
      atteint par `0x404cf878: b.mi #0x4cfa08` ;
    - `0x404cfa8c: fadd s21, s1, s21`, `0x404cfa90: fcvtzs w9, s21`,
      `0x404cfa94: fcvtzs w8, s22`, `0x404cfaa0: ubfiz x8, x8, #9, #9`,
      `0x404cfaa4: and x9, x9, #0x1ff`, `0x404cfaa8: add x8, x20, x8`,
      **`0x404cfaac: ldrb w8, [x8, x9]`** → `0x0 + 0xa400 + 0x14d = 0xa54d`.
    `x20` est donc le pointeur de table passé en `x4` (NULL au moment du fault) :
    `0x404cfaac` est **à l'intérieur** de `0x4ce05c`, pas dans une fonction
    séparée. Le bloc `0x404cfa08` lit une table de 512x512 octets indexée par
    `(angle, elevation)` avec `x20` comme base.
    Correction de l'analyse statique précédente (entry 64) : `0x4fd3c0..0x4fd430`
    lit `[0x537a000]` et `[0x537a0d8]`, **pas** directement `[0x537a760]` /
    `[0x537a838]` ; le lecteur de `[0x537a760]` est `0x4cdf00`, et l'écrivain
    de `[0x537a838]` est `0x503714`.
    Preuve dynamique en cours via `PB_WATCH_TABLE=late --profile`
    (`.tmp/watch_v4.log`) : le watch ne s'arme qu'au marqueur monde, puis
    enregistre chaque écriture sur `[0x537a760]` / `[0x537a838]` avec PC + backtrace.
    Aucune attente ajoutée tant que la course n'est pas prouvée.
72. **Limite du watch dynamique** : vérification directe avec Unicorn 2.1.4 —
    `uc.mem_write()` **ne déclenche pas** `UC_HOOK_MEM_WRITE` (0 événement reçu sur
    `0x1000..0x1fff`). Donc `PB_WATCH_TABLE` ne voit que les stores AArch64 émis
    par le code invité, pas les `memcpy`/`memset` exécutés par les shims Python
    via `self.wr` (lesquels ne journalisent pas leur destination). Cela explique
    aussi pourquoi aucun store statique vers `[0x537a760]` n'a été trouvé : une
    initialisation par `memset`/`memcpy` reste invisible pour le scanner statique.
    Si `PB_WATCH_TABLE=late` ne capture aucun `[TWATCH]`, il faudra ajouter un
    contrôle équivalent côté `Runtime.wr` (diagnostic seul) pour trancher.
73. **Preuve dynamique `watch_v4`** (`.tmp/watch_v4.log`, `PB_WATCH_TABLE=late --profile`,
    57m42s, `main` @ `c79fb8b`) : `[TWATCH] installed write watch on
    0x537a740..0x537a840` au marqueur `0x3f7fbe77` (poll #2124, t≈3455 s),
    puis **aucune écriture** (`[TWATCH]` = 1 ligne, l'installation) sur
    `[0x537a760]` ou `[0x537a838]` avant le crash identique de `t18`
    (`pc=0x404cfaac`, `x20=0`, `x4=0`, `addr=0xa54d`). Donc pas de course
    d'initialisation de ces deux cases après le marqueur : **aucune attente
    ajoutée** (conformément à l'instruction). Le watch tardif ne couvrait pas
    les écritures avant le marqueur, et `UC_HOOK_MEM_WRITE` ne voit pas les
    `uc.mem_write` des shims Python : une vérification sur toute la durée
    (`PB_WATCH_TABLE=1` + `[HWATCH]` + trace `PB_TRACE_X4=1`) est lancée dans
    `.tmp/watch_full_v5.log` (tâche `AU6TQq`) pour trancher définitivement et
    identifier lequel des deux chemins (`0x4cdf08` = `[0x537a760]`, ou
    `0x4fd430` = `[0x537a000]`/`[0x537a0d8]`) fournit `x4` à `0x4ce05c`.
74. **Étude d'un point de sauvegarde juste avant le crash** (`runtime/checkpoint.py`,
    opt-in `PB_CHECKPOINT_DIR` / `PB_CHECKPOINT_PC` / `PB_CHECKPOINT_THREAD` /
    `PB_CHECKPOINT_X4_NULL`) :
    - **Mémoire** : `uc.mem_regions()` (~2,8 Gio mappés), blocs non nuls de
      256 Kio compressés zlib dans `mem.bin.z` + table d'index dans `state.json`
      (test synthétique : 1,1 Mio non nuls → 13 Kio compressés, save ~20 s,
      restore ~3 s) ;
    - **Registres** : `save_context` du thread courant + `regs[0..30]`, `sp`,
      `pc`, `nzcv`, `q[0..31]`, `tls`, `specific` pour **tous** les threads ;
    - **Threads / ordonnanceur** : `state`, `wait_kind`/`wait_obj`/`wait_mutex`,
      `pending_ret`, `retval`, `on_exit` (par nom de méthode), `join_retval_ptr`,
      `looper`, `wake_time`, `handles`/`next_handle`/`free_tids`, mutex/cond/sem/
      rwlock/barrier/join/once waiters ;
    - **Shims** : allocateur (`heap_ptr`, `alloc_sizes`, `_blk_addrs`,
      `_blk_sizes`, `_free_set`, `_free_sorted`, compteurs), `files`/`file_objs`,
      `dlsym_cache`, `thunks`, `jstrings`, `java_objects`, `java_natives`,
      `jni_method_ids`, `_rand_*`, `_sort_jobs`, `loopers`, `sl_*`, compteurs
      d'imports et native stubs ;
    - **Objets Vulkan** : `VulkanBridge` côté Python (instance, physical devices,
      surfaces, hwnd, `call_names`, `unknown_names`) enregistrés dans `state.json`.
      Les vrais objets hôtes (`VkDevice`, `VkImage`, `VkDeviceMemory`, mappings,
      swapchains, ~165 768 appels `vk*`) appartiennent à `vk_bridge.dll` (15
      exports `vkb_*`, **aucune** API de dump/restore d'état). Conclusion :
      un **rollback in-process** (même processus, objets Vulkan conservés) est
      faisable et permet d'itérer sur le crash sans refaire ~58 min de monde ;
      une restauration **inter-processus** demanderait d'ajouter des exports
      d'export/import d'état natifs dans `vk_bridge.cpp`, ou de recréer tous les
      objets Vulkan.
    - Validation : `.tmp/test_checkpoint.py` (round-trip mémoire/regs/threads/
      shims), test du hook `PB_CHECKPOINT_PC`, `verify.ps1` 5/5 + CTest 3/3 OK.
75. **BUG CRITIQUE dans le watch guest, corrigé** (`fed2bc3`) : `_hook_table_write`
    comparait l'adresse absolue invitée (`0x4537a760`) à un offset relatif à la base
    (`0x537a760`), donc **aucune écriture invitée n'était jamais journalisée**, même
    si le hook se déclenchait. Tous les « `[TWATCH]` = 0 écriture » de l'entrée 73
    et de `watch_v4` / `watch_full_v5` sont donc **invalides** ; seul `[HWATCH]`
    (comparaison `self.base + off`, correcte) était fiable. Correction :
    `rel = addr - self.base` puis `rel <= off < rel + size`.
    Test de sensibilité `.tmp/test_table_watch.py` (exécute `str x0, [x1]` sur
    `0x4537a760` et `0x4537a838`, puis `wr`/`wr64` via les shims) :
    2 `[TWATCH]` guest + 2 `[HWATCH]` shim, **OK**. Le watch couvre donc bien
    les deux côtés et toute la durée (`PB_WATCH_TABLE=1` au démarrage).
76. **Chaîne d'appels de `0x40503714` (écrivain de `[0x4537a838]`)** :
    `t24` (`start=0x403d28cc`, thread monde) → attente ack `0x449205a=1`
    (`0x403d2918..0x403d2934`) → `0x403d294c: bl 0x404a2144` (inconditionnel)
    → `0x404a39c0: bl 0x404feb34` (inconditionnel, atteint même si `w19=0`)
    → bloc `0x405036c8` : `ldrb w9,[0x4537a642]; cmp w9,#1; b.ne 0x405036e0`
    → `ldr x8,[0x4537a760]; cbnz x8, 0x40503704` →
    `0x402e57a4("Data/Additional/TerrainDetail.dat", &buf)` (ouvre via
    `AAssetManager_open` + `funopen`, fichier trouvé 129562 octets) →
    `0x40503714: str x8, [0x4537a838]`. Puis `t24` écrit le marqueur
    `0x3f7fbe77` à `0x403d2970`. Donc l'initialisation **devrait** avoir lieu
    avant le marqueur monde, sans condition Android bloquante vue statiquement ;
    la vérification dynamique avec le watch corrigé est en cours (`v7`).
77. **Correction du lecteur `0x404fd430`** : `x8 = 0x4537a760`,
    `0x404fd418: ldr x9,[x8,#0xd8]` = `[0x4537a838]`,
    `0x404fd41c: ldr x8,[x8]` = `[0x4537a760]`,
    `0x404fd42c: csel x4, x8, x9, eq` → `x4 = [0x4537a838]` si non nul,
    sinon `[0x4537a760]`. Le trace `X4` de `watch_full_v5` montrait
    `[0x4537a838] = 0x5acbb230` (non nul) et `x4 = 0x5acbb230` pour les 120
    appels de `t26`, donc `0x4fd430` n'est pas le chemin qui fournit `x4=0` au
    crash ; les deux autres appelants directs de `0x404ce05c` sont
    `0x404cdf08` et `0x404f04ec`, qui lisent tous deux `[0x4537a760]`.
78. **Point de sauvegarde** : correction de `_thread_from_dict` (référence `rt`
    manquante pour `on_exit`), ajout de `PB_CHECKPOINT_RESTORE=<dir>` et
    `PB_CHECKPOINT_RESTORE_REPEATS=N` pour restaurer N fois dans le même
    processus et rejouer le crash avec les objets Vulkan hôtes conservés.
    `verify.ps1` 5/5 + CTest 3/3, `.tmp/test_checkpoint.py` OK.
    `PB_WATCH_TABLE=1 PB_TRACE_X4=1 PB_CHECKPOINT_DIR=.tmp/cp_precrash
    PB_CHECKPOINT_PC=0x4cfaac PB_CHECKPOINT_THREAD=t18` lancé dans
    `.tmp/watch_cp_v7.log` (tâche `VehkST`) : watch corrigé dès le départ,
    trace des 4 points `X4` dont `0x4f04ec`, checkpoint juste avant
    `0x404cfaac` dans `t18`.
79. **Validation du watch (test de sensibilité)** : `.tmp/test_table_watch.py` exécute
    un vrai `str x0,[x1]` invité sur `0x4537a760` et `0x4537a838`, puis écrit via
    `wr`/`wr64`. Après le correctif `fed2bc3`, on obtient 2 `[TWATCH]` (guest) et
    2 `[HWATCH]` (shim). Le run réel `watch_cp_v8.log` (watch actif dès le
    démarrage) a capturé 2 écritures réelles sur `0x4537a838` :
    - `pc=0x40503714` (t27, `str x8,[x20,#0x158]`, val `0x593db160`, backtrace
      `0x40503700 <- 0x4a39c4 <- 0x3d2950`) ;
    - `pc=0x405047e0` (t27, `stp xzr,xzr,[x19,#0x118]`, remet `[0x4537a838]=0`).
    **Aucune écriture sur `0x4537a760`** sur toute la durée (guest et shim).
80. **Confirmation dynamique du 3e appelant** : `watch_cp_v8.log` montre
    `[X4] 0x4f04ec hit#1/#2 thread=t18 x4=0x0 ... lr=0x404efe90 <- 0x50f4a8`
    et `tbl=[0x0,0x0,0x0,0x0]`. `0x404f02ec: ldr x4,[x19,#0x120]` avec
    `x19=0x4537a640` (calculé depuis `0x404efd9c: adrp x24,#0x4537a000;
    add x24,x24,#0x64c; sub x19,x24,#0xc`) charge donc `[0x4537a760]=0` dans
    `x4`, puis `0x404f04ec: bl 0x404ce05c` mène au fault `0x404cfaac`.
    Le chemin `0x4fd430` de t27 utilisait `[0x4537a838]=0x593db160` (non nul).
81. **Vrai écrivain de `[0x4537a760]` trouvé** : `0x404f8e30..0x404f8e44`
    (`0x404f8d50`) calcule `x8=0x4537a641`, `x1=x8+0x11f=0x4537a760`, puis
    `bl 0x402e57a4("Data/Additional/TerrainDetail.dat", &[0x4537a760])` ;
    `0x402e5818: str x0,[x19]` écrit le buffer dans `[0x4537a760]`. Le seul
    appelant de `0x404f8d50` est `0x4039e360`, dans le thread `t23`
    (`start=0x4039b918`). Mais avant `0x4039e360`, `t23` fait 3 lookups
    `0x4017bcf0` sur `TexGroupEnvDiffuse_0.amct`, `TexGroupEnvSpecNormal_0.amct`,
    `TexGroupEnvMaskMetal_0.amct` (`0x4039df70`, `0x4039e07c`, `0x4039e180`) ;
    chacun fait `cmn w0,#1; b.eq` vers `0x4039e6d0/6f0/710`, sautant tout le
    bloc (dont `0x404f8d50`). Les probes v10 montrent que `0x4039e360` et
    `0x404f8d50` ne sont **jamais atteints** ; en revanche `0x405036e8` et
    `0x405036fc` sont atteints dans `t27` (chemin de repli : `[0x4537a760]==0`
    → chargement direct dans `[0x4537a838]`, puis libération). Donc au moins un
    des 3 lookups Env de `t23` retourne -1 et empêche l'initialisation de
    `[0x4537a760]`. Les 3 assets existent et sont ouverts ailleurs dans le log.
82. **Checkpoint** : corrections `0962ede` (bytearray/set) et `f7b6fa6`
    (objets fichier hôtes dans `file_objs` + threads terminés référencés par
    `handles` via `live_tids` + fallback `__unsupported__`). Smoke test réel
    (25 s, `PB_CHECKPOINT_PC=0x57322c`, replay 1) : save 23,9 s, restore 0,9 s,
    replay OK. Run `cp_replay_v11.log` (tâche `H3wN3i`) lancé avec
    `PB_PROBES=0x4039df84,0x4039e088,0x4039e18c,0x4039e6d0,0x4039e6f0,0x4039e710,0x4039e360,0x404f8d50,0x404f8e44`
    + checkpoint `0x4cfaac`/`t18` + `PB_CHECKPOINT_REPLAY=2` pour confirmer la
    branche Env fautive et rejouer le crash 2 fois.
83. **Checkpoint validé par double restauration** (`cp_replay_v11.log`, tâche `H3wN3i`) :
    `[CHECKPOINT] saved to .tmp\cp_precrash` (`regions=11`, `mapped_bytes=2796068864`,
    `nonzero_bytes=724869120`, `compressed_bytes=387958393`, `threads=43`, `save_s=19.465`),
    puis `[RESTORE] #1` (4,579 s, 34 threads) et `[RESTORE] #2` (4,128 s, 34 threads).
    Les 3 blocs `[FAULT]`+`[REGS]`+`[UCERR]` (original + 2 replays) sont **octet pour
    octet identiques** : `pc=0x404cfaac`, `lr=0x404cf558`, `addr=0xa54d`, `x4=0x0`,
    `x20=0x0`, `x8=0xa400`, `x9=0x14d`, `x26=0x4537a640`, tous les `x0..x28`, `sp`,
    `x29/fp` identiques. Le point de sauvegarde est donc fidèle et reproductible.
84. **Correction dynamique de l'hypothèse Env de l'entrée 81** : les 9 probes de `v11`
    (`0x4039df84`, `0x4039e088`, `0x4039e18c`, `0x4039e6d0`, `0x4039e6f0`, `0x4039e710`,
    `0x4039e360`, `0x404f8d50`, `0x404f8e44`) ont **0 hit** sur toute la durée, et
    aucun `[STOP]` / `__assert2` n'apparaît dans `clean_v3.log`, `watch_cp_v8.log`,
    `cp_replay_v10.log` ou `cp_replay_v11.log`. Les 3 `0x405b6620` des branches
    `0x4039e6d0/6f0/710` sont bien `__assert2` (GOT `0x405cfb70`), donc une lookup
    Env retournant -1 aurait arrêté le run par `StopExecution`. L'hypothèse « un des
    3 lookups Env échoue et fait sauter `0x404f8d50` » est donc **réfutée à l'exécution** :
    `t23` (`0x4039b918`) n'atteint tout simplement **jamais** `0x4039df70` ni
    `0x4039e360` avant le crash. Les ouvertures `TexGroupEnv*_0.amct` du log (2 jeux
    à t=14 s) proviennent d'un autre thread (chargement texteurs de `t1`), pas de `t23`.
    Run complémentaire `env_probe_v12.log` (`--hold 1200`, probes sur
    `0x4039de00/0x4039de54/0x4039df70/0x4039df84/0x4039e360/0x404f8d50/
    0x404feb34/0x405036e8/0x405036fc/0x40503714/0x405047e0/0x403d28cc/0x403d294c/
    0x404a39c0/0x4f04ec/0x4cfaac`) : seul `0x3d28cc` (entrée du thread monde `t27`) est
    atteint ; à t=1017 s `t23` est encore dans les stubs natifs `memcmp`/`memcpy` de sa
    phase d'init précoce (`0x4039c3b0` à t=324 s). Dans `v11`, `t23` enchaîne les
    `sleep`, ouvertures de fichiers, `pthread_join` et `qsort` (dont `n=44639` à
    t=3222 s) jusqu'à t=3526 s, sans jamais parvenir à `0x4039df70`.
85. **Chaîne complète et cause réelle du pointeur NULL** :
    - Appelants de la fonction contenant `0x503714` (VA `0x40503714`, fonction
      `0x404feb34`) : **unique** appelant `0x404a39c0: bl 0x404feb34` dans
      `0x404a2144`, lui-même appelé par `0x403d294c: bl 0x404a2144` dans
      `0x403d28cc` (thread monde `t24`/`t27`), après `ack=0x449205a=1`. Confirmé
      dynamiquement : `[TWATCH] #1 pc=0x40503714 bt=0x40503700 <- 0x4a39c4 <- 0x3d2950`
      (t=4784 s dans `v8`), puis `[TWATCH] #2 pc=0x405047e0` (t=4916 s, remet à 0).
      À `0x405036e8`, `[0x4537a760]==0` → branche de repli `0x405036fc: bl
      0x402e57a4("Data/Additional/TerrainDetail.dat", &buf)` → `0x40503714: str x8,
      [0x4537a838]` → libération immédiate en `0x405047e0` ; `[0x4537a760]` reste NULL.
    - L'initialisateur légitime de `[0x4537a760]` est `0x404f8d50` (via
      `0x404f8e30..0x404f8e44` → `0x402e57a4("Data/Additional/TerrainDetail.dat",
      &[0x4537a760])` → `0x402e5818: str x0,[x19]`), appelé uniquement depuis
      `0x4039e360` dans `t23`. **Aucun appel Android ni condition d'asset ne l'en
      empêche** : c'est un problème d'ordre/speed d'exécution des threads — `t23` n'a
      pas encore atteint `0x4039e360` quand `t18` consomme `[0x4537a760]` via
      `0x404f02ec: ldr x4,[x19,#0x120]` puis `0x404f04ec: bl 0x404ce05c` → fault
      `0x404cfaac` (`[X4] 0x4f04ec hit#1/#2 thread=t18 x4=0x0 tbl=[0,0,0,0]`).
      Aucun faux pointeur ni table vide n'a été écrit à la main.


86. **Session 2027-01-01 - accélération Dynarmic, `PB_RAMP_HOLD`, entrée en jeu réelle** :
    - Gains de perf (dans `PaymeBack-Project-main/`, committés dans `65cee915`) :
      stubs ARM64 natifs `lroundf`, `llrintf`, `rand_r`, `pthread_getspecific`,
      `pthread_setspecific` (`runtime/arm64_stubs.py`) ; fast heap C++ et fast ctx C++
      dans `a64_jit.dll` (stress/self-tests OK, bug `bytes_live` corrigé) ;
      `VK_PRESENT_MODE_IMMEDIATE_KHR` forcé (fallback MAILBOX) dans `vk_bridge.cpp`.
      FPS au menu/jeu : ~0,95 -> ~4-5 fps (run `hold` : 531 présents sur 320 s,
      `[SUMMARY] C++ fast heap live=478 MiB`, 0 FAULT/UNIMPL).
    - `PB_RAMP_HOLD=1` (opt-in dans `runtime/a64runtime.py`) : tant qu'aucune entrée
      (pointeur fenêtre ou tap scripté) n'est vue après le loader release, le hook
      ramp remet `draining=False` dès que `max_prog >= 0x100`, donc pas de drain ni
      d'event 5 et l'écran titre reste affiché. `PB_RAMP_MENU_ST` passe à `0` par
      défaut (le redirect vers l'écran `0x444fb0a8` restait noir car l'état 0 ne
      tick/act rien quand `p1920==0`).
    - Run `hold` (env validé : `PB_BACKEND=dynarmic`, `PB_RAMP_FIX=1`,
      `PB_RAMP_HOLD=1`, `PB_RAMP_MENU_ST=0`, `PB_MENU_FIX=0`, `PB_FAST=1`,
      `PB_LOG_SILENT=1`, `PB_VK_QUIET=1`, `PB_FPS=1`, `PB_FRAME_COUNT=1`,
      `PB_HEAP_MB=4608`, `PB_POKE_REL='0x40313a70:0xd503201f:12;0x430560f0:1:20'`,
      `PB_PRESENT_MODE=immediate`, `PB_TAP_AT='1212,80'`,
      `PB_TAP_AFTER_RELEASE=25`, `PB_TAP_EVERY=8`, hold 320) : loader ready à ~162 s,
      tap à ~192 s -> drain -> event 5 -> le jeu entre naturellement en gameplay 3D
      interactif (objectifs type "Explore the basement", "Investigate the lover",
      "Balance the scale", prompts `E / Read / Take`, objets manipulés) jusqu'à 320 s,
      EXIT 0, ~4-5 fps (dernier FPSLOG 5,29 fps), aucun crash. Captures fenêtre :
      `.tmp/view/hold_after_tap_4s.png`, `hold_after_tap_14s.png`, `hold_live.png`,
      `hold_live2.png`.
    - **Piège de diagnostic** : la capture BMP du swapchain (`PB_CAPTURE_DIR`) sort
      noire sur de nombreux présents (alternance / timing de readback) alors que la
      fenêtre réelle affiche correctement. Le "fondu au noir" du menu n'était donc pas
      un bug de rendu : ne pas conclure depuis les BMP, vérifier avec
      `.tmp/snap_window.py` (capture fenêtre) ou des snapshots. Les captures BMP
      servent tout au plus à l'analyse de frames non noires.
    - Analyse statique utile : `0x444fb0a8` = idx6 (écran titre cible de l'état 0x12),
      `0x444fd250` = idx7 (affiché en état 0) ; `tick_screen` type 8
      (`0x404355b4`) = fade `[x0+0x14]` + clamp `[x0+0x2034]` (1..3),
      `201c=0, 2024=1, 2030=6`, pas du dessin ; `SetScreen` type 8 ne touche que des
      globals audio/assets.
