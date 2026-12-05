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
- `lift/recompiled30` e `work/EBOOT.elf`: o modo de 30 fps (o jogo como saiu). `work/port30/` é igual ao
  `port60/`, com `recompiled` → `lift/recompiled30`. O `recompiled30` é o `recompiled60` (com todas as edições à
  mão) com as 98 funções que o patch de 60 muda trocadas pela versão original, feito por `tools/ds_lift_mode.py`
  (2026-12-05). Ao editar o `recompiled60` à mão, refaça o 30: os lifts crus estão em `lift/ds30/raw60` e
  `raw30` (`lift/ds30/lift_raw.sh`, mais `tools/fix_r1_return.py` em cada um), e
  `python3 -I tools/ds_lift_mode.py lift/ds30/raw60 lift/ds30/raw30 lift/recompiled60 lift/recompiled30.new`.
  A ferramenta avisa (MANUAL) se uma edição à mão cair numa função que o patch de 60 muda.
- `work/nchain_shapes.txt`: os formatos de job de SPU verificados.
- `work/shader_seed/`: 5803 shaders SPIR-V e 27997 receitas de pipeline (seed id `ds-20261204-1`). É o seed do
  Linux (`ds-20261203-1`, 4375 shaders e 16377 receitas, backup em `shader_seed.bak-20261203`) mais o cache de uma
  jogada no Windows até o chefe final. Os shaders gravados antes de 2026-12-03 23:31 (glslang 15) ficaram de fora.
  Teste sem janela: 27997 de 27997 receitas compilaram, 0 falhas, em 96 s com 8 threads.

No Windows, recrie `work/port60` com junctions (`mklink /J`) ou cópias, seguindo o mesmo layout.

## Compilar no Windows (nativo)

Script nativo: `packaging/windows/build_windows.ps1 [toolchain] [engine] [launcher] [modules] [package]`
(sem Visual Studio: LLVM + CRT/SDK do MSVC via xwin em `work\win`; `DS_BUILD`/`DS_OUT` mandam o build para
outro disco). Pegadinhas já resolvidas nele:

- xwin no Windows: layout `--use-winsysroot-style` (o padrão cria symlinks, que pedem privilégio) e as pastas
  de lib renomeadas de `x86_64` para `x64` (o que `/winsysroot` procura);
- o xwin não traz a CRT de debug: o toolchain (`toolchain-clangcl-native.cmake`) testa o compilador em Release;
- launcher: `RUSTFLAGS` quebra no espaço de "Windows Kits" (junctions em `work\win\xwin\libs`) e não chega aos
  build scripts com `--target` (a variável `LIB` chega);
- `defaults.env`: o `run.sh` só desliga o park watch se `work/parkwatch_off` existir.

`build_windows.sh` continua sendo a referência dos parâmetros:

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

## Sincronizar Linux e Windows

O git é a ponte. Antes de trabalhar, `git pull`; ao terminar uma etapa, commit e push (quando o dono pedir).
O trabalho de 2026-12-03/04 no Windows foi feito num zip, sem git, e importado à mão no Linux (commit
`f965fc0`, merge `cdf304d`). Clone o repositório no Windows também.

- Edite com final de linha LF: `ppu_sysprx.cpp`, `ppu_hle.cpp` e `SMAA-License.txt` vieram em CRLF do Windows e
  apareciam como reescritos por inteiro no diff.
- Código só do Windows (APIs Win32, SEH, registradores de debug) fica dentro de `#ifdef _WIN32`, com um stub
  no `#else`. Na importação, o hwwatch e a varredura de ponteiros do heapwatch (`ppu_loader.cpp`) não
  compilavam no Linux.
- O lift privado tem que ser o mesmo nos dois lados. Em 2026-12-04, o `tools/ds_jobwait_native.py` foi aplicado
  também no lift do Linux, e os dois ficaram idênticos. No Linux, `ds_job_wait` devolve 0, então a espera gira
  como antes.

**Linux em 2026-12-04, depois do merge:**
- engine, módulo de 60 fps, launcher e AppImage recompilados;
- seed `ds-20261204-1` em `work/shader_seed`;
- F2 copiado para `~/.config/deadsouls-port`.

Teste sem janela de 60 s:
- 60 flips/s;
- 3260 voltas do chain nativo, sem STALL;
- seed importado (5803 shaders);
- 27997 receitas pré-compiladas, 0 falhas.

A impressão digital do glslang no Linux é a mesma do Windows novo (`f94f0e00efe37055`). A etapa de shaders
(`PS3RECOMP_VK_PREWARM_ONLY`) também funciona no Linux.

## Estado (2026-12-03)

### Corrigido (2026-12-03, falta confirmar jogando): o travamento no boot do Windows

- **Causa:** corrida no fim de cada volta do chain nativo. O interpretador lia um comando por vez; o job de fim
  de volta (`JOB 4029C780`, logo antes do `NEXT` para o início) rodava num worker na hora, o PPU via a volta
  pronta e regravava a lista inteira com JTS **antes** de o interpretador ler o `NEXT`. Ele então esperava
  num JTS que ninguém ia trocar. O STALL mostrava `JTS wait` no slot depois do job de fim de volta.
- **Correção:** `nc_interp_main` lê a lista por linha de 128 bytes, como o DMA do kernel do SPURS (o `NEXT`
  vem junto com o `JOB`); relê ao mudar de linha, quando um JTS é trocado e depois do GUARD.
  `DS_NC_LINE=0` volta ao comportamento antigo (A/B). O STALL agora também imprime os últimos 96 comandos
  decodificados.
- **Reproduzido no Windows nativo:** 3 de 3 execuções travavam (voltas 166, 402, 672); com a correção, 90 s
  sem STALL (4469 voltas). `packaging/windows/test_run.ps1` roda o pacote sem o launcher, com o mesmo ambiente.

### Corrigido (2026-12-03, falta confirmar jogando): áudio "estourado" no Windows

- **Causa:** buracos de 5 ms, não clipping. No ritmo por QPC do WASAPI (`cellAudio.c`), quando a fila do
  dispositivo caía abaixo de 4 blocos (o relógio da placa anda um pouco mais rápido que o QPC; uns 40 s depois
  do boot), o relógio re-ancorava e misturava 2 blocos com 8 µs de intervalo. O jogo escreve um bloco por
  notificação, bem em cima da hora, então o segundo saía vazio: cerca de 150 por minuto.
- **Correção:** fila baixa adianta o relógio ¼ de bloco por bloco, e duas misturas nunca ficam a menos de
  meio bloco. `PS3_AUDIO_PACE=burst` volta ao comportamento antigo.
- **Medido:** 151 blocos mudos em 60 s antes, 1 em 85 s depois. `AUDIO_GAPLOG=1` loga cada bloco vazio com o
  intervalo desde a mistura anterior.

### Corrigido (2026-12-03, falta confirmar jogando): crash no início da batalha (Windows)

- **Causa:** bug do buffer de `FILE*` da UCRT. Em certas sequências `fseek`+`fread` (ex.: ler 0x4000 até 0x22000,
  voltar para 0x21800 e ler 0x800), o `fread` devolve bytes de outro offset, enquanto o `ftell` diz o certo. O glibc
  não tem isso. As entradas SLLZ pequenas (≤ 0x800) que ficam no meio de um setor do `battlestart.par` são lidas
  pelo caminho de cache de setor (`E6562C`: lê o setor de 0x800 no buffer `01618948` e descompacta a partir de
  `buf + (offset − setor)`). O setor vinha errado, o `E5801C` falhava (sem magic SLLZ) e o erro era ignorado. O
  GMT ficava sem ser escrito, era marcado como carregado e a memória era reaproveitada: daí o tamanho de lixo e o
  alloc NULL.
- **Prova offline:** um programa C com a mesma CRT (/MT) refazendo as 120 leituras do fd 16 do log dá 8 erradas,
  exatamente as que falharam no jogo. Com `setvbuf(_IONBF)`, dá 0.
- **Correção:** `fs_host_unbuffer` (`ppu_fs.cpp`) deixa sem buffer os `FILE*` do cellFsOpen/SdataOpen no Windows.
  `DS_FS_CRTBUF=1` volta ao comportamento antigo (A/B).
- O use-after-free da `cloth_mesh` (tid 4) que aparecia na investigação era consequência, não causa.
- **Confirmado jogando:** a batalha passou.
- Diagnósticos removidos do pacote (2026-12-03):
  - `patch_allocmap.py --revert` no lift e módulo recompilado;
  - `defaults.env` de volta às 41 linhas originais.
  - Backups: `KenzanGame_60.dll.bak-diag` e `defaults.env.bak-diag`.
  - O código de diagnóstico no engine (`ppu_loader.cpp`: `[ldr]`, `[sllz]`, `DS_LZTEST`, heapwatch…) ficou, mas só
    roda quando a variável de ambiente correspondente é ligada.
- Depois disso, ele notou quedas de fps que não acontecem no Linux. Os diagnósticos pesavam, mas a causa
  principal era outra (abaixo).

### Corrigido (2026-12-03, falta confirmar jogando): engasgos de shader no Windows

- **Medido no log de uma sessão:** os workers compilaram 9 mil pipelines novos (75 s de trabalho). A imagem foi
  segurada 93 vezes ("frames not shown for a missing pass"), a pior com 453 ms. Do seed, só 1.106 dos 17.631
  pipelines pré-compilados foram usados.
- **Causa:** as chaves `.spv` do cache incluem a impressão digital do glslang.
  - O Linux (AppImage/nix) usa o **glslang 16.2.0 com o SPIRV-Tools embutido** (`ENABLE_OPT`, os passes de
    legalização do HLSL; o engine pede `disableOptimizer = false`).
  - O Windows usava o 15.4.0 com `ENABLE_OPT=OFF`.
  - Por isso o seed (feito no Linux) nunca acertava no Windows.
- **Correção:**
  - glslang 16.2.0 com o SPIRV-Tools `fbe4f3ad…` e o SPIRV-Headers `04f10f65…` (os commits do `known_good.json`),
    em `work\win\glslang16-install`. O `build_windows.ps1` já faz isso.
  - Impressão digital nova: `f94f0e00efe37055` (antes `1cbf1b1afab6b051`). O seed acerta (0 misses no boot).
- Os 20 mil pipelines do seed foram compilados uma vez, offline (9 min sem janela), no cache do driver
  (`%LOCALAPPDATA%\ps3recomp\shader_cache\...\pipelines.bin`). Agora a pré-compilação leva 1,7 s.
- **Num PC novo**, o primeiro boot vai compilar esses pipelines em segundo plano, por uns minutos.
- Pacote: `KenzanRecomp.exe` novo; o anterior (glslang 15) ficou em `KenzanRecomp.exe.bak-g15`.
- (2026-12-04) O `pipelines.bin` tinha inchado para 467 MB (pipelines do glslang 15 + os novos), e cada
  regravação em segundo plano custava mais. Ele foi apagado e refeito offline (560 s sem janela):
  - ficou com 235 MB;
  - prewarm de 20.337 das 20.339 receitas em 0,9 s;
  - 2 draws esperaram, no total de 1 ms.
  - O `pipelines.rcp` foi mantido.
- **Etapa de shaders no launcher (2026-12-03):**
  - Engine: `PS3RECOMP_VK_PREWARM_ONLY=1` (`vk_pipe_async.inc`) roda o jogo sem janela e faz o prewarm em todos
    os núcleos menos 2. Depois salva `pipelines.bin`/`.rcp` e sai.
  - `PS3RECOMP_VK_PREWARM_PROGRESS=<arquivo>` grava `feitos total estado` (0 compilando, 1 pronto, 2 parado) a
    cada 250 ms; se `<arquivo>.stop` existir, ele para mantendo o que já compilou.
  - Launcher: `launcher/src/shaders.rs`. A etapa roda sozinha depois da instalação + verificação, e há o card
    "Shaders" na aba Install (com Skip). O PLAY fica bloqueado enquanto ela roda. Logs em
    `logs/shader_step_{out,err}.txt`.
  - Medido neste PC (i5-12400F, AMD): 20.473 pipelines em 142 s com 8 threads (antes, com 3, eram 9 min).
  - **O driver da AMD guarda um cache próprio por executável:** um exe novo (ou renomeado) recompila tudo,
    mesmo com o `pipelines.bin` pronto, e incha o `pipelines.bin`. Depois de trocar o engine, rode a etapa.
  - Backups: `KenzanRecomp.exe.bak-preshader` e `Dead Souls Launcher.exe.bak-preshader`.
- **Cópia antiga depois de reinstalar (2026-12-04):** a reinstalação guarda o jogo anterior em `game.old-<segs>`
  (20 GB). `launcher/src/oldcopy.rs` + `old_copies_card` (Home e Install) oferecem apagar, com confirmação, depois
  que a verificação da cópia nova passa e sem nenhuma etapa rodando. Backup: `Dead Souls Launcher.exe.bak-oldcopy`.

### Em teste (2026-12-04): a thread principal esperando jobs de SPU no Windows

- **Medido jogando (mapa lotado de NPCs, batalha):** a thread principal fica a ~88% mesmo a 60 fps. O
  `[jobwait]` mostra 50–56 ms/s de espera por job (`dsja`) em média e até 340–362 ms/s nas janelas pesadas. A
  espera mais longa a cada 5 s fica quase sempre entre 1,2 e 1,4 ms.
- **PGO (cena 1, `D:\DeadSouls\pgo`):** não mudou a thread principal (89,5% → 88,4%) nem a tela de título.
- **Causa:** a espera do JTS no interpretador do chain (`usleep(20)` em `nc_interp_main`) cai no sono ocioso
  (`ps3w_idle_sleep_ns`: 0,5–1,5 ms por cochilo depois de 2 ms parado). O PPU troca o JTS e fica girando à
  espera do job até o interpretador acordar.
- **Correção (`spu_jobrec.c` `nc_jts_nap`, Windows):** o cochilo longo também acaba quando uma thread PPU
  começa a esperar um job. `ds_yield`/`ds_sleep_us` (`spu_njobs.c`) chamam `ds_nc_kick` se o papel da thread
  (`ps3_host_place_role`, novo em `host_place.c`) for MAIN ou PPU. `DS_NC_KICK=0` volta ao comportamento
  antigo (A/B).
- **Medido sem janela na tela de título (mesmo exe, A/B duas vezes):**
  - espera por job: de 16,4–16,8 para 3,8–3,9 ms/s;
  - espera mais longa: de 1,0–1,1 para 0,11–0,12 ms;
  - custo: +0,13–0,15 núcleo (desligar o sono custava +1,5).
- Falta medir jogando.
- **Espera nativa dos jobs (2026-12-04, no pacote):**
  - `tools/ds_jobwait_native.py <lift>/recompiled60` (já aplicado no lift privado, 26 esperas) troca a espera
    girando por `ds_spin_wait_ext_ea(n, busy_ea)`. No Windows, ela dorme em `ds_job_wait`
    (`spu_jobrec.c`: `WaitOnAddress` numa geração que cada job do chain nativo incrementa; o aviso só sai se
    houver alguém esperando). `DS_JOBWAIT_NATIVE=0` volta a girar. Módulo em `D:\DeadSouls\build\m60jw`.
  - Tela de título (A/B sem janela): antigo 2,36 núcleos e 17 ms/s de espera; só o kick 2,47 e 3,8 ms/s;
    nativo 2,46 e 3,2 ms/s. Nenhuma espera bateu no limite de 2 ms. O ganho de verdade, se houver, é no mapa
    lotado (50–360 ms/s de espera): falta medir jogando.
- **Amostrador por thread (2026-12-04):** `PS3_SAMPLE=5 PS3_SAMPLE_THREADS=1 [PS3_SAMPLE_FROM=<s>]`
  (`ppu_loader.cpp`). Por thread: CPU exata (`GetThreadTimes`, com o kernel), onde ela roda (amostras no nosso
  código) e onde ela espera (chamada do Windows + quem chamou, pela pilha). Endereços do exe: religue uma
  cópia com `/DEBUG` (`D:\DeadSouls\build\linksym.cmd`, gera `KenzanRecomp_sym.exe/.pdb`) e rode
  `llvm-symbolizer`; o pdb só tem símbolos públicos (funções `static` saem com o nome do público anterior).
  - **Achado:** o Windows não tem libavcodec, então `cri_video_native.c` não entra e os vídeos da CRI são
    decodificados no SPU emulado (`spu_0009`, duas SPUs), mais o conversor YUV→RGBA (`spu_0008`, emulado nos
    dois sistemas). Na tela de título, as 4 threads de SPU somam ~1,3 núcleo nisso.
  - Outros na tela de título: o interpretador do chain usa ~21% de um núcleo, quase tudo em
    `SwitchToThread` e nos cochilos (12% em kernel); a thread do gcm usa ~16%, girando em
    `cellGcm_fifo_kick_wait`.
- **Flip dormindo e interpretador sem giro (2026-12-04, no pacote):**
  - Causa do item 4 do amostrador: o limitador de 60 fps (`PS3_FLIP_LIMIT=1`, `gcm_flip_request` em
    `cellGcmSys.c`) espera o próximo vblank num laço de `ppu_gcm_pump()` + `Sleep(0)`. No Windows o `Sleep(0)`
    volta na hora, então a thread principal girava até um frame inteiro em toda cena leve (no Linux,
    `nanosleep` de 250 µs). Agora dorme 250 µs num timer de alta resolução. `PS3_FLIP_WAIT_SPIN=1` volta ao
    antigo.
  - `DS_NC_SPIN_US` (`nc_jts_nap`): quanto tempo o JTS gira antes de cochilar. Antes eram 2000 µs; o padrão
    agora é 0, porque o kick já acorda o cochilo.
  - Medido na tela de título (sem janela, espera nativa ligada):
    - antigo: 2,49 núcleos, principal a 62%;
    - só o flip: 1,90 núcleos, principal a 8%;
    - flip + giro 0: 1,73 núcleos.
    - Em todos, 60 fps; a espera por job ficou entre 3,4 e 4,2 ms/s.
- **Pacote (2026-12-04):** `KenzanRecomp.exe` com o kick, a espera nativa, o flip dormindo e o giro 0 (backup
  `.bak-preflip`); `KenzanGame_60.dll` sem PGO, com as 26 esperas nativas (`m60jw`; a de PGO cena 1 ficou em
  `.bak-pgo1`, a de cena 1+2 em `D:\DeadSouls\build\m60use2`). Etapa de shaders refeita (7 s, sem recompilar).
  Sem janela na tela de título: 1,75 núcleos, principal a 8%, 60 fps. Falta jogar.
- **Testes sem janela:** use `PS3RECOMP_VK_SHADER_CACHE=<pasta temporária>` e `PS3RECOMP_VK_PIPE_PREWARM=0`.
  Um exe novo ou renomeado faz o driver da AMD recompilar tudo e incha o `pipelines.bin` do jogador.
- Ainda não confirmei se o Linux usou exatamente esse commit do SPIRV-Tools. O seed acertou, então ao menos os
  shaders testados batem.

### Em teste (2026-12-03): CPU alta no Windows (a ventoinha não para)

- **Medido jogando:** 3,4 núcleos ocupados, com 3 threads a 100%: uma SPU (`spu_exec_thread_proc`), a
  principal e uma pthread.
- **Causa provável:** no Windows, as esperas abaixo de 1 ms (`ds_sleep_us`, `usleep` e `nanosleep` via
  `win32_posix_min.c`) giram em QPC + `SwitchToThread`. Quem espera trabalho com sleeps de 20 µs ocupa um
  núcleo inteiro; no Linux o `nanosleep` dorme. Exemplos: o `gs-task-native` passa cerca de 4,7 s de cada 5 s
  esperando, e o interpretador do chain espera num JTS.
- **Mudança:** `ps3w_idle_sleep_ns`. Depois de 2 ms seguidos só de sleeps (menos de 50 µs de trabalho entre
  eles), a thread dorme num waitable timer de alta resolução.
  - `DS_IDLE_SLEEP=0` volta a girar; `DS_IDLE_AFTER_US` ajusta o limiar.
  - **Medido na tela de título (A/B de 30 s):** de 3,95 para 2,31 núcleos; a thread mais quente caiu de 100%
    para 57%. Continua a 60 fps, com o áudio perfeito. Está no pacote; falta ver o fps jogando.
- **Causa do crash da batalha (2026-12-03):** não é falta de memória.
  - O tamanho pedido vem de `func_00E6A908`, que lê `object+0x34` + índice×64. Na falha, o objeto
    (`61A59800`) ainda estava **sem relocação**: `+0x34 = 0x0002E3FC`, um offset de arquivo, que aponta para o
    código do jogo, e os outros campos também eram offsets crus. Daí o tamanho de lixo (0x96FA0180) e o NULL.
  - Provável corrida entre o carregamento/relocação de um recurso (battlestart.par, aberto 2 vezes logo
    antes) e o uso dele.
  - `DS_FS_READ_BUF=1` (`ppu_fs.cpp`) loga cada leitura com o buffer de destino, a thread e o lr.
  - Na falha, o heapwatch redespeja o objeto 30 e 300 ms depois.
  - Os dois estão ligados no `defaults.env` do pacote.
- **Mais 2 crashes (DS_FS_READ_BUF):**
  - Os objetos ruins (`61A59800`, `61A3E080`) ficam na região `619E2000..` onde o `common.par` é lido no
    boot (área temporária, reaproveitada depois). O conteúdo muda a cada vez e não bate com o arquivo.
  - O crash vem logo depois da última leitura do `battlestart.par`: tid 10 lê pedaços em `40276B00` (staging)
    e cabeçalhos de 0x800 em `01618948`; tid 1 usa os dados.
  - Bem antes, o runner nativo roda o sub-chain `0150EAA0` (jobs `01241400`, que confiei sem a verificação
    do shadow).
  - **A/B com `DS_NATIVE_CHAIN=0`: crashou idêntico.** Mesmo objeto `61A3E080`, mesmo tamanho `0x7E85280`
    e mesma memória da jogada anterior, partindo do mesmo save. Ou seja:
    - não é o runner nativo (ele foi religado);
    - não é corrida: é determinístico.
  - O objeto é de **outro tipo**: um nó com floats e ponteiros para vizinhos.
  - `func_0034CD0C` pega o ponteiro em `entidade+0x11C` (com o byte `+8 == 1`) e chama
    `func_00E8BD98(ptr, 0)`; antes, salva e altera `[0150BCA0+4/+8]`.
  - Na falha, o heapwatch agora varre a RAM atrás de onde esse ponteiro está guardado e imprime cada lugar
    lido como `entidade+0x11C`.
  - **Varredura (3ª queda, objeto `61AA3180`):** o ponteiro está num pedido de carregamento do
    `battlestart.par`.
    - O par é lido assim: TOC de 0x3000 em `619E2000`, pedaços comprimidos no staging `40276B00`, pedaços
      crus direto no destino. Tudo é descompactado para `619E5000..61B9A000`, a mesma região que o
      `common.par` usou no boot.
    - O objeto ruim fica **dentro da área descompactada** e o conteúdo não é um cabeçalho de motion.
    - Hipótese: um pedaço descompactado sai com tamanho ou conteúdo errado e desloca o resto.
  - As cópias em `hdd0` e no disco são idênticas (o hash bate). Os natives `zz_nj_dsj*` não usam `long`.
  - **Próximo A/B:** `DS_NATIVE_JOBS=0` no `defaults.env` do pacote (backup em
    `defaults.env.bak-nativejobs`).
  - **4ª queda (objeto `61AA3180`, pedido em `619E9000`, byte `+8 == 1`, tamanho 0x1000 cru):** o crash vem
    **com o `battlestart.par` ainda sendo lido** (última leitura em 0x15F000 de 0x16A800). Pela TOC, o único
    arquivo cru de 0x1000 ainda não lido é o nº 134 (`p_WHA_aim_stand.gmt`, em 0x168000), e nenhuma leitura
    foi para `61AA3180`. Ou seja, o pedido foi marcado pronto **antes** de os dados chegarem: o conteúdo lá
    não aparece descompactado em `battlestart`, `common` nem `all.par` (SLLZ conferido offline, 136 arquivos
    batem de tamanho). Só no Windows: o Linux jogou 3 h sem isso. Suspeita: ordem/sincronização entre a
    thread de leitura (tid 10) e quem marca o pedido pronto.
  - **`DS_NATIVE_JOBS=0` crashou igual** (objeto `61A1C580`, pedido `619D0600`, de novo com o
    `battlestart.par` em 0x15F000). Mas esse A/B **não desligou os jobs nativos**: com `DS_NATIVE_CHAIN=1`, o
    runner roda os dsj* nativos por conta própria (`nj_run` em `spu_njobs.c`), e o `DS_NATIVE_JOBS` só
    controla o modo "live" do chain emulado. E no A/B antigo com `DS_NATIVE_CHAIN=0`, o live estava ligado.
    Até aqui, nenhum teste rodou com todo o SPU emulado. Próximo: `DS_NATIVE_CHAIN=0` + `DS_NATIVE_JOBS=0`
    (backup em `defaults.env.bak-allnative`).
  - **Tudo emulado (`DS_NATIVE_CHAIN=0` + `DS_NATIVE_JOBS=0`) crashou idêntico**: objeto `61A3E080`, tamanho
    `0x7E85280`, igual a uma queda anterior. **Os jobs nativos estão descartados**; os dois voltaram a 1.
    - Nessa jogada, o `battlestart.par` foi carregado inteiro na 1ª batalha (fd 16, até 0x169000). Na 2ª, foi
      recarregado nos mesmos endereços e o crash veio de novo logo após a leitura em 0x15F000: sempre no mesmo
      ponto do fluxo. Ou seja, é determinístico, não é corrida de tempo.
    - O destino do pedido (`61A3E080`) guarda um objeto vivo de outro tipo (floats e ponteiros para vizinhos
      `61A3xxxx`). Suspeita: a mesma memória está sendo usada para duas coisas.
    - A varredura agora imprime a estrutura inteira que guarda o ponteiro (hex + texto), para ler o nome do
      arquivo do pedido.
  - **O pedido é `battlestart/e_zom_generate_dead_atk_04_st.gmt`** (TOC nº 49: SLLZ, 0x1000 descompactado,
    0x465 compactado em 0x92973). Ele cabe inteiro no bloco de 0x800 lido em 0x92800 (para `01618948`), então
    é descompactado direto do buffer de cabeçalho. O destino `61AA3180` saiu igual em 2 jogadas, mas com um
    conteúdo diferente a cada vez, e nunca um GMT.
    - A descompressão SLLZ é PPU levantado (`func_00E584E0`, laços de byte), igual nos dois sistemas.
    - **`DS_HWWATCH=<ea>,...`** (`ppu_loader.cpp`): até 4 palavras nos registradores de debug da CPU, em todas
      as threads. Cada escrita é logada com a função escritora (lifted, engine ou CRT), a thread e a pilha do
      host; na falha do heapwatch, imprime as últimas 32 escritas. Testado no boot. Está no `defaults.env` com
      os 4 destinos já vistos.
  - **Resultado do hwwatch:** dessa vez o pedido era `e_zom_arrange_manekin_m.gmt` (outro GMT pequeno
    compactado, 0x1000). O destino `61A3E080` é **um objeto vivo** desde a aventura entre as batalhas.
    - Ele foi alocado pela tid 1 via `func_00010768` (malloc do jogo), lr `000227FC`, chamado de
      `00022510`/`0002D378`; zerado por `0004CA90`.
    - A tid 4 grava floats nele a cada frame (`func_00FCD66C`, `00030748`).
    - Na 2ª batalha, o carregador de motion manda o arquivo para esse mesmo endereço: **dois donos da mesma
      memória.**
    - Na 1ª batalha, esses endereços tinham dados do `battle.par`/`a130.par` (descompactador
      `func_00E5801C`).
  - **Heap do jogo:** malloc `0x10768`, free `0x107DC`, push `0x10614` e pop `0x1069C`, sob o lwmutex do
    gerente em `0x0151A230`. Há uma pilha de heaps por thread: `+0x1018` é o id da main, `+0x1020` o número de
    slots, `+0x1028+8i` os ids, e as pilhas ficam em `+0x10A8 + i*0x1004`. Uma thread fora da tabela usa a
    pilha da main.
    - **`DS_HEAPSTACK=1`** (gancho em `ps3_hle_call`, nid `sys_lwmutex_unlock`, `ppu_sysprx.cpp`): loga cada
      malloc/free em `DS_HEAPSTACK_LO..HI` com thread, slot, profundidade, heap e chamador. Avisa uma vez por
      thread que cai na pilha da main. Está no pacote com `61A10000..61AB0000`.
    - Resultado: tudo em `61A10000..61AB0000` vem do heap 5 (`0151A6E0`), na tid 1; nenhuma thread cai na
      pilha da main.
  - **`DS_HEAPMAP=1`** (`ppu_loader.cpp`): a cada 20 ms lê a tabela dos 14 heaps do gerente (base/fim e 5
    sub-faixas) e imprime quando muda, com `OVERLAP` entre heaps. No boot não há sobreposição: o heap 5 é
    `61731D00..63031D00` (25 MB) e contém os 4 destinos do crash. Os sub-heaps são aninhados (o sub1 do heap 7
    fica num bloco do heap 7).
  - **`DS_ALLOCMAP=1`**: o mapa de todos os blocos vivos dos dois alocadores do jogo.
    - `tools/patch_allocmap.py <lift>/recompiled60` embrulha no lift privado as funções internas:
      - alloc de heap `71AA4`/`7216C`, free de heap `71BEC`;
      - memalign `FC32DC`, malloc `FC1494` e free `FC0670` do mspace.
      - Cada wrapper avisa o engine por `ps3_hle_call(0xD5A1A11C)`. `--revert` desfaz.
    - Alarmes: `OVERLAP` (bloco novo sobre um vivo, com os dois donos e a cadeia de chamadas), `OUTSIDE`
      (bloco fora do seu heap) e `UNKNOWN FREE`.
    - Na falha do heapwatch, `ds_allocmap_dump` imprime o dono atual do destino e a história dele.
    - `DS_ALLOCMAP_WATCH` loga ao vivo cada evento que toca os endereços listados.
    - Boot + título: 0 alarmes, 60 fps. No pacote (DLL e exe novos; backups `*.bak-allocmap`), com
      `DS_HEAPSTACK=0`.
  - **Resultado do allocmap: é um uso depois de liberar (use-after-free).** Nenhum alarme de alocador: os
    heaps estão sãos.
    - Na aventura, a tid 1 aloca um objeto-grade de 0x10FF0 (malloc `0x10768`, lr `000227FC`).
    - Ele mora no membro `+0x190` de um dono, e o destrutor do dono (`func_00FCEAD8`, via free `0x1084C`)
      o libera no meio da aventura.
    - A `mt_task_thread` (tid 4) **continua atualizando a grade todo frame**, sem parar. A cadeia é
      `3F518 → 246D0 → 302B0 → 2D6A0 → 22BA4 → FCD66C`.
    - Na 2ª batalha, o heap entrega essa memória (já livre, legitimamente) a um GMT de 0x1000. A tid 4
      escreve floats no cabeçalho dele, o tamanho vira lixo e o alloc devolve NULL.
    - **Falta saber por que a tid 4 não larga o objeto.** Ou o Windows quebra a sincronização que a
      desregistra, ou no Linux o mesmo UAF existe e não acerta nada.
    - Checagem `STALE` (kind 7, antes do corpo das 5 funções da cadeia): avisa quando r3/r4/r5 apontam para
      memória já liberada e imprime o r3 de cada nível (a entidade). Não disparou: a memória já estava
      reaproveitada.
    - `DANGLING` (na liberação, varre as entidades vistas pela tid 4 e confere de novo 1 s depois) achou o
      dono:
      - É um **`cloth_mesh`** (a string `cloth_mesh.h` está ao lado do vtable base `011D5480`).
      - O destrutor dele (`31310`, que deleta; `31188`, o base) tira a malha da lista do gerente de tarefas
        (`func_00C70A64` embutida: vetor em `M+0xFC`, contagem em `M+0x100`, com `M = [[0x014EC864]+0x234]`).
        Depois deleta os filhos (o dono da grade, `FCEAD8`) e se libera.
      - A `mt_task_thread` (`func_00C70D90`) percorre `M+0x904` e `M+0xFC` e chama `3F518(malha)` para cada
        item. Ela continua chamando para a malha morta: a remoção não a tirou da lista que a tid 4 percorre.
    - Sonda `[cloth]` (kinds 8 e 9, na entrada e na saída de `31188`, `31310` e `C70D90`): mostra G, M e a
      posição da malha nas listas de M e de cada gerente que a tid 4 percorre. No boot, a tid 4 percorre
      `61835300`, cujo vetor `+0xFC` fica dentro do próprio objeto (`+0x104`).
- Na mesma jogada, a 2ª batalha passou sem crash. O alocador `0150BCA0` não falhou e terminou com 21 MB vivos
  (9280 allocs, 3400 frees). O crash depende de tempo e de memória: continuar olhando o heapwatch.

### Em teste (2026-12-03): crash no início da primeira batalha

- **Determinístico, no Linux e no Windows:**
  - ao carregar `battlestart.par`, o runner nativo chega ao CALL em `4029D090` do sub-chain `0150EAA0`, que
    fica no bss (montado em tempo de execução);
  - o sub-chain tem formato de job não verificado, então o runner devolve ao chain emulado no meio da volta;
  - em seguida vêm escritas e chamadas nulas, e o jogo morre.
  - As devoluções em JOB e JOBLIST se recuperam; esta, em CALL, não.
- **Diagnóstico:** o log agora imprime os comandos do sub-chain recusado, com o formato de cada job.
- **Teste:** `DS_NC_SUB_TRUST=1` roda o sub-chain nativo mesmo assim.
  - Com ele a primeira batalha passou.
  - Os formatos do sub-chain (`01241400:8:A:0:8001000:8` e `01241400:10:A:0:8001800:8`) foram para o
    `nchain_shapes.txt` do pacote, e a opção saiu do `defaults.env`.
- **Mas o crash de verdade é outro:** ele voltou no início da 2ª batalha, sem devolução nenhuma.
  - A escrita nula sai de `func_00E8BD98`: o alocador do jogo (objeto em TOC-0x7640, método do vtable +0x10,
    alinhamento 0x80) devolveu NULL, e o código usa o ponteiro sem testar.
  - Ou seja, falta de memória num heap do jogo: provável vazamento, ou um pool que o port esgota.
  - Instrumentação: `DS_HEAPWATCH=1` (`ppu_loader.cpp`, ligado no `defaults.env` do pacote do Windows).
    - Embrulha os métodos alloc e free desse vtable, trocando as entradas no mapa de endereços; só as
      chamadas indiretas contam.
    - Loga a cada 10 s e em cada falha: por alocador, as chamadas, os blocos e bytes vivos, e os 12 call sites
      que mais seguram memória.
    - TOC-0x7640 (`0135A278`) aponta para `01508B90`, que guarda o alocador **atual**. O watch segue esse
      ponteiro e embrulha cada classe nova que aparece ali; o método original é achado pelo `ctr`.
    - No boot, o alocador atual vira `0150BCA0` (vtable `011D3E30`, alloc `00010ADC`, free `00010C4C`). É por
      ele que passa a alocação do crash (lr `00E8BE04`).
    - Falta o log de uma jogada até a 2ª batalha.

### Visto uma vez (2026-12-04): save novo preso depois de uma batalha

- O `USER01` foi gravado, mas o callback de arquivo do jogo, que deveria abrir o `sNN.png` do ícone, nunca voltou.
  A tela ficou parada a 60 fps. Ao fechar: `save in flight: yes`.
- As 5 gravações anteriores da sessão e as 20 da seguinte passaram. O save preso (L14) ficou sem `PARAM.SFO`,
  então o jogo não o mostra.
- Se acontecer de novo, aperte F2 antes de fechar para ver o estado das threads.

### (histórico) Bug: o jogo trava no boot no Windows (não acontece no Linux nem no Wine)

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

- **Preparação (2026-12-04):**
  - As pastas do jogador deixaram de ser as do Kenzan (`kenzan-port`) e viraram `deadsouls-port`: dados no Linux
    (`layout.rs`; um `kenzan-port` com o BLUS30826 é movido uma vez, `migrate_data`), configurações do menu
    (`vk_overlay.cpp`, `config.rs`, `run.sh`), mods (`ppu_fs_mods.h`), atalho do Linux (`shortcut.rs`) e cache
    spirv. Backups `*.bak-rename`. No Windows, o `settings.ini` dele foi copiado à mão para `%APPDATA%\deadsouls-port`.
  - Textos "inFAMOUS 2 port" visíveis ao jogador trocados (caixa de erro do módulo, cabeçalho dos ini); "Project
    page" do F2 aponta para este repositório.
  - Licenças de terceiros em `packaging/licenses/` (os três scripts copiam para `licenses/`).
  - README: tirado o aviso do travamento no Windows; pastas novas; explica que o pacote leva o `EBOOT_60.elf` e o
    seed de shaders (decisão dele: manter e avisar).
  - Launcher: `--remap-path-prefix` nos scripts, para o `C:\Users\<nome>` não ir para o exe.
  - **O `package` do `build_windows.ps1` usa `$Build\build-engine` e `$Build\m60`; neste PC os builds bons são
    `work\win\build-engine16` e `D:\DeadSouls\build\m60jw`.** O pacote de lançamento foi montado à mão em
    `D:\DeadSouls\release\DeadSouls-Windows` (445 MB, sem jogo, saves, logs ou backups).

- Repositório: `IvanBarbosaFilho/Yakuza-Dead-Souls-Recomp`, hoje **privado**. O verificador de atualização
  do launcher usa a API pública do GitHub, então o repositório (ou um de releases) precisa ser público no
  lançamento. Tag `v0.1.0`.
- Assets: `DeadSouls-x86_64.AppImage` e `DeadSouls-Windows.zip`, os nomes que o `launcher/src/update.rs` procura.
- O `README.md` ainda é o do Kenzan e precisa ser reescrito para o Dead Souls.
- Saves do pacote: `<pasta do launcher>\work\gamedata\dev_hdd0\home\00000001\savedata`.
