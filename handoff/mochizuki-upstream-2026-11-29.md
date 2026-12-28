# Handoff: mochizuki v0.0.8.3 (+ núcleo da v0.0.9) -> v0.1.0-hotfix (2026-11-29)

Branch `mz-010` (de `rc-0.7.0` 0a5ef71c2), worktree `wt-mz010`. Upstream GitLab mochizuki0323/DLSSNR-AMD, tag
v0.1.0-hotfix = `c538883` (v0.1.0 = `a0b75c3` + `3913439`, v0.0.9 = `9503f6b`). Detalhes técnicos e números em
`third_party/mochizuki/UPSTREAM.md` (Sync to v0.1.0-hotfix, patches 36-38, seção CC_SMALL_FP8_OPTIMIZED). Relato com
tudo marcado MEDIDO/LIDO em `opt-loop/mz-010-2026-11-29/RELATO.md`.

## Como foi feito

Merge de três vias (base 931c50f, ours, theirs c538883) num rascunho em `D:\mz010\merge`, com tudo em LF. Shaders, data,
build, records e headers do núcleo como o upstream; `nr_graph.cpp` e `nr_renodx.*` mesclados (1 + 3 conflitos);
`nr_runtime.cpp/.hpp` ficaram nossos (a composição da 0.0.7) e receberam à mão só a parte de rede; `nrvk.hpp`,
`nr_pal_binary.hpp`, `nr_pipeline_binary.hpp`, `nr_gpu_arch.hpp` e o nosso `build_network.py` do Windows ficaram.

## Entrou

- CC_SMALL_FP8_OPTIMIZED (substitui o EXPERIMENTAL) com Quality / Performance / Ultra Performance; pastas
  `dlssnr-amd\aco\small-optimized*` (dentro de aco\: o pin-mochizuki.ps1 do instalador já aceita três níveis lá);
  pesos feitos pelo host no primeiro uso. Chave `MochizukiSmallOptimizedLayers` (0/2/3), menu "Optimized layers".
- Style Grade Acceleration: `MochizukiStyleGradeAcceleration` (padrão on, como o upstream), menu "Faster grade". Inclui
  o conserto do hotfix (aliases dos *_grade_accel h16/hp).
- Passes (fast) Interleaved (do 0.0.9): `MochizukiRenoFastMethod=4` + `MochizukiRenoFastInterleaved{Passes,Preset,Depth}`.
  Núcleo: `EngineFrame::history`; host: `Stage::network_motion`.
- Estágio RenoDX do upstream inteiro (Preprocess fundido, upsample fundido, imagens sob demanda, Neutral SDR).

## Ficou fora (e por quê)

- Frame reuse: atrasa as entradas do FG que acompanha (XeSS FG, FSR FG, DLSS-G) e divide a rede em dois quadros; o
  nosso OpenFG, o XeFG e o FSR FG do OptiScaler não são acompanhados. Precisaria portar o atraso para cada FG nosso.
- Identificação de GPU do upstream (GpuArch, ids por LUID): o host escolhe RDNA4/RDNA3/RDNA2 (as redes RX 7000/6000 são
  nossas; a do upstream recusa RDNA2). Nada a ganhar agora.
- Robustez de pipeline por feature habilitada no device: o nosso device é do host; manter a nossa regra dá os mesmos bits.
- Rotação de histórico, Pre/Post history (diagnóstico), pasta em Documentos para jogo sem escrita, rota D3D12 direta,
  NR Control, HUD FIX, wilsjo2, rede RDNA3 do upstream: host deles / não cabem no nosso.

## Provas (RX 9070 XT, fora de jogo)

Ver RELATO.md e UPSTREAM.md: padrão byte a byte igual à candidata (12/12 HDR, SDR 5/6 + não determinismo antigo no 310.8
4K SDR), forçados RDNA3/RDNA2 12/12, Silver Optimized 4/4, grade tabela 4/4; novas: grade rápido ~111 dB, Small
Optimized 1080p 5.15/4.85/4.57 ms (CC_SMALL_FP8 5.98), Interleaved +0.05 ms. Checagens de pipeline RDNA3 119/119, RDNA2
105/105. Prewarm RDNA4 refeito (40 pipelines, shaders 124).

## Pacote

`send\mz-010\cyberpunk\` (LEIA-ME.txt em pt-BR). Não instalado. O instalador não foi mexido: para publicar, o payload do
mochizuki precisa ser fixado de novo (pin-mochizuki.ps1) com a pasta deste build; a pasta `aco\experimental` deixa de
existir.
