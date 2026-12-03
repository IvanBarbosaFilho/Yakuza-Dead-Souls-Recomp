# Yakuza: Dead Souls — port para PC (ps3recomp, LLE)

Port de **Yakuza: Dead Souls (BLUS30826 v01.00, só a versão dos EUA)** para Linux e Windows, sobre o motor
ps3recomp (herdado do port do Kenzan: os nomes `KenzanRecomp`, `kenzan` e `KZ_*` vêm daí). Responda sempre em
**português**.

## Regras do dono do projeto

- **Commit e push só quando ele pedir.** Identidade dos commits:
  `-c user.email=185492043+IvanBarbosaFilho@users.noreply.github.com -c user.name=Ivan`, com o trailer
  `Co-Authored-By: Claude <noreply@anthropic.com>`. Não commite direto na branch padrão sem ele pedir.
- **Código derivado do jogo NUNCA entra no git**: lift PPU/SPU, EBOOT, shaders traduzidos, arquivos do jogo.
  Fica fora do repositório (veja "Dados privados"). Não reproduza código do jogo nas respostas.
- Não peça para ele jogar só para medir desempenho. Meça quando ele mesmo se oferecer, ou offline.
- Meça antes de prometer ganho de desempenho.
- Não abra janelas e não envie teclas enquanto ele estiver usando o PC. Pergunte antes.
- Não mate nem pause processos dele. Não apague dados dele (saves, settings) sem perguntar.
- Troca de binários: copie para `.new` e depois renomeie por cima (nunca deixe um arquivo pela metade).
- Faça backup de um arquivo antes de uma edição grande.

## Estrutura

| Caminho | O quê |
|---|---|
| `engine/` | o motor ps3recomp (runtime PPU/SPU, RSX→Vulkan, libs do sistema) |
| `port/` | o executável do engine (`main.cpp`, `CMakeLists.txt`, `deadsouls.manifest`) |
| `launcher/` | launcher em Rust (instala da ISO, settings, PLAY, verificação de atualização no GitHub) |
| `packaging/linux/build_appimage.sh` | gera `DeadSouls-x86_64.AppImage` |
| `packaging/windows/build_windows.sh` | gera `DeadSouls-Windows/` (cross-build **a partir do Linux**: clang-cl + xwin) |
| `tools/build_module.py` | compila o lift no módulo do jogo (`KenzanGame_60.dll` / `libInfamous2Game_60.so`) |
| `tools/make_shader_seed.py` | gera o seed de shaders a partir de um cache que já jogou o jogo |
| `run.sh` | o lançador de desenvolvimento no Linux; **é a fonte das configurações padrão** (`KZ_PRINT_ENV=1` → `defaults.env` do pacote) |

No Linux, `game/`, `work/` e `port/{lle,lle_spu,out,recompiled,spu}` são links para um SSD fora do repo.

## Dados privados (fora do git)

O pacote `DeadSouls-private.7z`, entregue à parte, tem:

- `lift/lle`, `lift/lle_spu`, `lift/out`, `lift/recompiled60`, `lift/spu`: o lift do jogo, que é a entrada
  do `tools/build_module.py`. No Linux, `work/port60/` é uma pasta de links: `recompiled` → `lift/recompiled60`,
  `lle`/`lle_spu`/`out`/`spu` → `lift/…`, e o resto (`CMakeLists.txt`, `main.cpp`, `stubs.cpp`,
  `kenzan_game.cpp`, `config.toml`, `run.sh`, `sha1_portable.h`) → `port/`.
- `work/EBOOT_60.elf`: o EBOOT com o patch de 60 fps.
- `work/nchain_shapes.txt`: os formatos de job de SPU verificados.
- `work/shader_seed/`: 4375 shaders SPIR-V e 16377 receitas de pipeline (seed id `ds-20261203-1`).

No Windows, recrie `work/port60` com junctions (`mklink /J`) ou cópias, seguindo o mesmo layout.

## Compilar no Windows (nativo)

Ainda não existe script nativo. `build_windows.sh` é a referência dos parâmetros:

- **Engine:**
  `cmake -S port -B <build> -G Ninja` com clang-cl, `-DCMAKE_BUILD_TYPE=Release`,
  `-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`, `-DPS3RECOMP_DIR=<repo>/engine`, `-DPS3RECOMP_RSX_VULKAN=ON`,
  `-DPS3RECOMP_BUILD_TESTS=OFF`, `-DPS3RECOMP_RL_ACHIEVEMENTS=OFF`, `-DPS3RECOMP_VULKAN_INCLUDE_DIR=<Vulkan SDK>/Include`,
  SDL2 2.32.10 (VC), glslang compilado com /MT (`-Dglslang_DIR`), `-DPS3RECOMP_REQUIRE_GUEST_PROGRAMS=ON`,
  e depois `ninja KenzanRecomp`.
- **Módulo:**
  `python tools/build_module.py --port work/port60 --engine engine --out <dir> --dll-dir <dir> --llvm <pasta do LLVM com bin/clang-cl e bin/lld-link> --host windows --jobs N`.
- **Launcher:** `cargo build --release` em `launcher/` (target msvc, `+crt-static`).
- **Pacote:** a seção `package` do script.
  - `defaults.env` vem do `run.sh` (precisa de bash: Git Bash serve), filtrado por
    `^(PS3|DS_|KZ_|GCM_|RSX_|PXN_|SPU_|ENG_)`, sem valores que sejam caminhos e sem
    `KZ_PRINT_ENV|PS3_FTRACE|PS3_JOBREC`.
  - O manifest em `port/deadsouls.manifest` (code page UTF-8) é obrigatório: sem ele, caminho com acento
    quebra o carregamento do módulo (erro 126).

O módulo, na build Windows, só enxerga o que o engine exporta: `PS3_MODULE_IMPORTS` / `PS3_MODULE_LIBC` /
`PS3_MODULE_VARS` em `engine/include/ps3emu/ps3_module.h` (variáveis: `ps3_module_vars.h` + `PS3_MV_DEF`). Um
símbolo indefinido no link do módulo quase sempre é uma entrada faltando ali.

## Estado (2026-12-03)

### Bug aberto: o jogo trava no boot no Windows (não acontece no Linux nem no Wine)

- **Sintoma:** tela parada no carregamento inicial, e nem o F2 responde.
- **O que o log mostra (`work/logs/last_run_err.txt`):**
  - o executor nativo do job chain de SPU (`engine/runtime/spu/spu_jobrec.c`, seção "NATIVE JOB-CHAIN
    RUNNER", `DS_NATIVE_CHAIN=1`) para em **221 voltas** e nunca mais roda nenhum job;
  - `[nchain] 5 s: 221 guard passes, 0 jobs`, o mesmo número em todas as janelas seguintes;
  - a thread principal fica esperando um job (`[blackbox] main thread waiting … on an SPU job`) e continua
    chamando `cellSpursJobGuardNotify`.
  - Logo na primeira volta já tinha travado uns 5 s e depois voltou.
- **Já descartado:**
  - condvar/mutex/sleep/prioridade do Windows (`engine/runtime/platform/ds_pthread_win.h` e
    `win32_posix_min.c` estão corretos);
  - park watch (`PS3_SPU_PARK_WATCH=0` agora está no `defaults.env`);
  - exceção no log;
  - tomada do chain na primeira notificação. No Windows, ela acontecia na primeira; no Linux e no Wine,
    sempre na segunda. Forçada no Wine com `DS_NATIVE_CHAIN_FIRST=1`, não travou. Mesmo assim, o padrão
    agora é assumir só na segunda.
- **Diagnóstico novo (ainda sem resultado do Windows):** quando há voltas pedidas e nenhum job rodou numa
  janela de 5 s, o log imprime:
  - `[nchain] STALL: interpreter at <pc> (cmd …), <fase> for N s` (fases: guard wait, JTS wait, SYNC wait,
    hand-back);
  - os 48 primeiros comandos do programa do chain.

  Isso diz em que comando o interpretador ficou preso. É o próximo passo.
- **Contorno, se precisar jogar enquanto isso:** `DS_NATIVE_CHAIN=0` (chain emulado, mais lento). O launcher
  aplica o `defaults.env` por cima do ambiente, então mude no próprio `engine/defaults.env` do pacote.

### Feito, mas não testado

- **Seed de shaders:**
  - `vk_sc_seed_import` e as receitas do seed em `vk_pipe_async.inc`, portados do engine do Kenzan;
  - os dois scripts de empacotamento copiam `work/shader_seed`;
  - o launcher já passa `PS3RECOMP_VK_SHADER_SEED=<modules>/shader_seed`.
  - Compila no Linux; ainda não rodou.
  - As chaves `.spv` incluem a impressão digital do glslang: se o glslang do Windows for outro, os `.spv`
    não acertam, mas as receitas de pipeline continuam valendo.
  - Para conferir: `PS3RECOMP_VK_SHADER_CACHE_STATS=1` e as linhas `shader cache: seed …` /
    `pipelines: seed recipes …` no log.

### Lançamento (quando estiver estável)

- Repositório: `IvanBarbosaFilho/Yakuza-Dead-Souls-Recomp`, hoje **privado**. O verificador de atualização
  do launcher usa a API pública do GitHub, então o repositório (ou um de releases) precisa ser público no
  lançamento. Tag `v0.1.0`.
- Assets: `DeadSouls-x86_64.AppImage` e `DeadSouls-Windows.zip`, os nomes que o `launcher/src/update.rs` procura.
- O `README.md` ainda é o do Kenzan e precisa ser reescrito para o Dead Souls.
- Saves do pacote: `<pasta do launcher>\work\gamedata\dev_hdd0\home\00000001\savedata`.
