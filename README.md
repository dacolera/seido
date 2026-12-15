# Seido

Emulador experimental de 3DO Interactive Multiplayer escrito do zero, em C11
puro, nos mesmos moldes do [Saton](https://github.com/dacolera/saton) (Sega
Saturn): mesma HAL, mesmo front end, mesmo modo de controle e a mesma
metodologia de testes contínuos de compatibilidade.

Regra do projeto: nenhum código de emulação pronto. O núcleo é todo próprio e
só precisa do compilador C, da libc e do `make`; nada de núcleos de CPU
prontos, nada de assembler externo (os programas de teste são montados à mão,
em hexadecimal). As partes de plataforma podem usar as bibliotecas do sistema
quando elas ajudam no desempenho, como o Vulkan para mostrar a imagem.

## Estado atual

A BIOS original (FZ-10) dá boot pelo disco: o kernel Portfolio sobe, confere
o disco (dipir) e passa o controle ao jogo. Os 32 discos da suíte canário
passam pela conferência e rodam o próprio código; a maioria já mostra
aberturas, logotipos e menus.

| Componente | Situação |
|---|---|
| ARM60 (ARMv3), interpretador | Conjunto de instruções completo nos modos de 32 bits, bancos de registradores, exceções, FIQ e IRQ, SWI, data abort, soft reset |
| Disassembler ARM | Completo, usado pelo `--trace` e pelo `--dasm` |
| Mapa de memória | DRAM e VRAM conforme a configuração do Madam (`msysbits`, com espelhamento), ROM espelhada em 0 até a primeira escrita na porta de diagnóstico, NVRAM de 32 KB |
| SPORT | Cópia de página pelo registrador serial com máscara e preenchimento de página (flash write) |
| Clio | Interrupções, contagem de linhas, 16 timers com recarga e cascata, barramento de expansão (seleção de unidade, poll, data abort para unidade ausente, travas do DIPIR) |
| Drive de CD | Drive MEI no barramento de expansão: identificação, modos, TOC, informações do disco, sub-Q, leitura de setores por PIO e por DMA |
| DSPP (som) | Conjunto de instruções completo, FIFOs de DMA de e para a memória, 44.100 amostras por segundo |
| VDLP | Lista de vídeo, tabelas de cor, cor de fundo, framebuffer com pares de linhas |
| CEL engine | Lista de CCBs, formatos empacotado e não empacotado de 1 a 16 bits, PLUT, projeção por quadrilátero de cada texel (escala, rotação, perspectiva), processador de pixels |
| Matrix engine | Produtos 4x4 e 3x3 e projeção por N/z, com os resultados defasados de uma operação |
| Player bus | Controle padrão |
| Imagens de disco | CHD v5 (descompressores LZMA, deflate e FLAC próprios), CUE/BIN e ISO |
| Janela, teclado, controles e som | Os mesmos do Saton: X11 pelo socket, Vulkan, controles pelo evdev, PulseAudio pelo socket |

## Uso

```
make            # gera build/seido
make test       # roda a suíte de testes e a conferência do núcleo

build/seido --bios panafz10.bin --disc jogo.chd --window
build/seido --bios panafz10.bin --disc jogo.chd --frames 1800 --png quadro.png
build/seido --bios panafz10.bin --frames 600 --verbose
build/seido --disc-info jogo.chd --verify
build/seido --dasm programa.bin 00000000
```

A BIOS e os jogos não acompanham o projeto: use a BIOS do seu próprio console
(imagem de 1 MB do Panasonic FZ-1 ou FZ-10) e cópias dos seus próprios discos.

Teclas: setas no direcional, Enter no P (play/pause), Z X C em A B C, A ou
Backspace no X (stop), Q W em L R, Esc para sair.

Controles: todo controle ligado comanda o controle 1, junto com o teclado.

| Controle | 3DO |
|---|---|
| Botões da esquerda, de baixo e da direita | A, B, C |
| Botão de cima ou Select | X (stop) |
| Ombros e gatilhos | L, R |
| Start | P (play/pause) |
| Direcional ou analógico esquerdo | Direcional |
| Select + Start seguros por 1 segundo | Sai do emulador |

A NVRAM (os saves) fica num arquivo entre uma execução e outra: com
`--window`, em `~/.local/share/seido/nvram.bin` (ou `$XDG_DATA_HOME/seido`);
com `--nvram ARQUIVO`, onde for indicado; `--no-nvram` desliga. Sem janela e
sem `--nvram` a memória começa vazia, para as imagens geradas não dependerem
de saves.

### Modo de controle

Com `--control DIR` o emulador fica à espera de comandos em `DIR/seido.sock`
e só avança quando recebe um pedido; outro programa (um script de teste, por
exemplo) o conduz pelo jogo. `seido --send DIR COMANDO...` manda os comandos
como um pedido e mostra a resposta:

```
seido --bios BIOS --disc JOGO.chd --window --control /tmp/tdo &
seido --send /tmp/tdo "speed max" "step 600" "press p" "step 120" "shot"
```

| Comando | Faz |
|---|---|
| `step N` | roda N quadros com os botões seguros |
| `hold BOTÕES` | botões seguros dali em diante (`a+p`, `none`) |
| `press BOTÕES [N]` | segura por N quadros (6) e solta |
| `shot [ARQUIVO]` | o último quadro em PNG (`DIR/screen.png`) |
| `peek ENDEREÇO N` | N bytes da memória, em hexadecimal |
| `poke ENDEREÇO VALOR [TAMANHO]` | escreve na memória (1 ou 4 bytes) |
| `save [ARQUIVO]` | grava a máquina inteira (`DIR/state`) |
| `load [ARQUIVO]` | volta a um estado gravado |
| `speed real` ou `speed max` | ritmo do console ou o mais rápido possível |
| `status` | nada; a resposta sempre traz o estado |
| `quit` | encerra o emulador |

Botões: `up`, `down`, `left`, `right`, `a`, `b`, `c`, `p` (ou `start`), `x`
(ou `stop`), `l`, `r`.

A resposta é um objeto JSON com o quadro, o PC e os registradores de estado
do ARM, as interrupções do Clio, o endereço da lista de vídeo do Madam, o
estado do drive de CD, quantos quadros a imagem está parada e o que os
comandos imprimiram. Um vigia confere cada quadro: instrução indefinida no
ARM, o ARM executando fora da memória ou passando 10 segundos sem atender
interrupção interrompem o pedido na hora, gravam `DIR/anomaly.png` e
`DIR/anomaly.state` e voltam com `"anomaly"` preenchido (e `--send` sai com
código 2).

## Testes contínuos de compatibilidade

A metodologia é a mesma do Saton.

### Varredura de uma biblioteca

`tools/sweep.sh` passa por todas as imagens de disco de uma pasta no modo de
controle, sem janela: cada jogo roda alguns minutos de console com P e A
apertados de tempos em tempos, com uma imagem a cada 30 segundos.

```
tools/sweep.sh --bios BIOS --out SAIDA [--minutes 3] [--jobs N] [--match TEXTO]
               [--list ARQUIVO] PASTA
```

`SAIDA/summary.tsv` traz uma linha por disco com o resultado (`ok`,
`anomaly`, `hang`, `crash`, `black`, `frozen` ou `needs`), o quadro alcançado
e o detalhe; cada jogo tem sua pasta em `SAIDA/games` com as imagens, a
última resposta e, nas anomalias, o estado gravado. Com o ImageMagick
instalado saem também folhas de contato com a última imagem de cada jogo.
`tools/cluster.sh SAIDA` agrupa os que não terminaram `ok` pela assinatura da
falha, o maior grupo primeiro.

### Suíte canário

`tests/canary_list.txt` tem 32 discos escolhidos para cobrir o hardware
inteiro (ARM60, CEL engine, matrix engine, VDL, SPORT, timers, DMA e DSP do
Clio, XBUS e CD, PBUS), um disco por thread num processador de 32 threads.
`tools/canary.sh` roda todos de uma vez e compara o resultado e o hash de
cada imagem com `tests/canary_baseline.tsv`; o relógio do console fica
parado numa data fixa para duas execuções tirarem as mesmas imagens.

```
tools/canary.sh --bios BIOS --out SAIDA [--jobs N] [--ref DIR] [--update] PASTA
```

Sai com 0 quando nada mudou ou só melhorou, 1 com regressão e 3 quando só as
imagens mudaram (para olhar).

### Linha de base contra regressões

`tests/baseline.tsv` guarda o resultado de cada disco da biblioteca na
última varredura completa aceita. `tools/regress.sh` roda de novo os discos
que estavam `ok` e acusa os que deixaram de estar (cada um passa duas vezes
antes de contar como regressão).

```
tools/regress.sh --bios BIOS [--jobs N] [--all] [--update] PASTA
```

### Página de compatibilidade

`tools/compat_page.py docs SAIDA/summary.tsv:BUILD` gera `docs/index.html`
e `docs/compat.tsv`, servidos pelo GitHub Pages a partir da pasta `docs`.
Notas e status conferidos à mão ficam em `tools/compat_notes.tsv`.

## Estrutura

O núcleo não fala com o sistema operacional. Tudo o que depende de plataforma
(arquivos, relógio, log, threads, vídeo, controle e som) passa pela HAL, e
cada plataforma tem a sua implementação em `src/platform/NOME`. O `make test`
confere isso: o núcleo só pode depender da HAL e de funções de memória, texto
e formatação da libc.

```
src/core/types.h        tipos e leitura/escrita big-endian
src/core/arm.c          CPU ARM60
src/core/arm_dasm.c     disassembler
src/core/tdo.c          mapa de memória, ordem de execução, estados gravados
src/core/madam.c        Madam
src/core/clio.c         Clio: interrupções, timers, linhas de vídeo
src/core/vdlp.c         processador da lista de vídeo e SPORT
src/core/cel.c          CEL engine
src/core/matrix.c       matrix engine
src/core/dsp.c          DSPP (som) e seus canais de DMA
src/core/cdrom.c        drive de CD no barramento de expansão
src/core/disc.c         imagens de disco (CHD, CUE/BIN, ISO)
src/core/chd.c          leitor de CHD
src/core/inflate.c      descompressor deflate
src/core/lzma.c         descompressor LZMA
src/core/flac.c         decodificador FLAC
src/hal/hal.h           interface entre o núcleo, o front end e a plataforma
src/platform/linux/     arquivos, relógio, janela X11, Vulkan, controles, PulseAudio, socket de controle
src/front/              conversão de som, PNG e modo de controle, iguais em toda plataforma
src/main.c              linha de comando
tests/                  testes do núcleo, da saída de som e dos controles
tools/                  varredura, canário, linha de base, agrupamento e página de compatibilidade
docs/                   página de compatibilidade (GitHub Pages)
```

## Licença e créditos

Seido é distribuído sob a licença BSD de 3 cláusulas (arquivo `LICENSE`).
Qualquer uso, cópia ou redistribuição, em código-fonte ou em binário, com ou sem
modificações, é obrigado a manter o aviso de copyright e dar crédito ao autor
original, dacolera. O nome do autor não pode ser usado para promover projetos
derivados sem autorização por escrito.
