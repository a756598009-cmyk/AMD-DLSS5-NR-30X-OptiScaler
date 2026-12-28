# OpenNR no Linux (Proton)

[English](LINUX.md) | Português (Brasil)

**Experimental, novo no OptiScaler 0.8.0-opennr.** O OpenNR roda no Linux pelo Proton, com o driver RADV do Mesa. Os
módulos continuam sendo DLLs de Windows dentro do prefixo do Proton do jogo; não há versão nativa deles para Linux. O
instalador é um programa nativo de Linux.

**Em jogo, tudo aqui só foi testado na RX 9070 XT.** As outras placas estão indicadas abaixo.

Discord: <https://discord.gg/2Tvt9KNWTt>

## O que é preciso

- **Placa**: uma RX 9000. Só a RX 9070 XT foi testada. As RX 7000, e as RX 6000 só com o preset K do OpenSR, recebem os
  mesmos módulos do Windows, mas ninguém jogou com elas no Linux, e lá elas podem ficar mais lentas que no Windows. Steam
  Deck e gráficos integrados RX 6000 não são suportados.
- **Driver**: o RADV do Mesa, **26.2 ou mais novo**. Abaixo disso o instalador avisa; a 26.2.8 é a versão mais antiga com
  que um testador jogou. O pacote é `vulkan-radeon` no Arch e no CachyOS (`libvulkan_radeon` no openSUSE),
  `mesa-vulkan-drivers` no Debian, Ubuntu e Fedora. O AMDVLK e o driver proprietário da AMD não foram testados.
- **Proton**: Proton Experimental ou GE-Proton 11. O instalador olha o vkd3d-proton com que o jogo rodou da última vez, não
  o nome do Proton, e avisa quando ele é velho demais: o OpenSR, o OpenRR e o OpenFG se recusam a iniciar nele.
- **Jogo**: um jogo DX12 de 64 bits que rode pelo Proton. Jogos Vulkan não foram experimentados no Linux (no Windows o
  OpenRR roda neles; o OpenSR neles é experimental e o instalador não o oferece).
- **Arquivos do DLSS**: como no Windows, os módulos leem as redes dos arquivos de DLSS do seu próprio jogo.
- **Para o instalador**: uma sessão de desktop (X11 ou XWayland) com libX11, libICE, libSM e fontconfig. Qualquer
  distribuição de desktop já tem; aberto sem uma delas, o instalador diz qual falta. Ele não precisa da biblioteca ICU do
  sistema. Precisa, sim, do **OpenSSL 3** (`libssl.so.3`): num sistema só com o OpenSSL 4, como o Fedora 45, ele fecha ao
  abrir com "No usable version of libssl was found". Instale o OpenSSL 3 ao lado (Fedora: `sudo dnf install
  openssl3-libs`); nada mais muda. Obrigado ao the Baron por achar isso.

Confira o seu driver com:

```
vulkaninfo --summary | grep -E "deviceName|driverInfo"
```

Deve aparecer `RADV` e a versão do Mesa.

## Instalar

1. Na Steam, escolha Proton Experimental ou GE-Proton 11 para o jogo (Propriedades > Compatibilidade), abra-o uma vez e
   feche. Isso cria o prefixo do Proton do jogo, que o instalador ajusta.
2. Baixe o `OpenNR-Installer-linux.tar.gz` nas
   [releases do instalador](https://github.com/zmodelerlover/OpenNR-Installer/releases), descompacte e abra:

   ```
   tar -xzf OpenNR-Installer-linux.tar.gz
   cd OpenNR-Installer-linux
   ./OpenNR-Installer
   ```

   O `OpenNR-Installer-linux-x64` solto na mesma página é o arquivo de onde o programa se atualiza.
3. Deixe-o achar os seus jogos. Ele lê a Steam (nativa, Flatpak e Snap, todas as bibliotecas), o Heroic (Epic, GOG, Amazon
   e jogos próprios), o Lutris e o Bottles, e dá para acrescentar qualquer pasta à mão. Só os arquivos da Steam foram
   conferidos com arquivos reais; os do Heroic, do Lutris e do Bottles, só com exemplos escritos por nós.
4. Abra a página do jogo, escolha o que quer (OpenSR, OpenRR, OpenFG, NR do mochizuki) e clique em Instalar. O jogo tem de
   estar fechado.
5. Abra o jogo e aperte **Insert** para o menu do OptiScaler. Ele mostra quais módulos estão rodando, ou por que um se
   recusou.

**Opções de inicialização: em geral não há nada a ajustar.** O Proton já carrega uma `dxgi.dll` que esteja ao lado do
jogo. Para os outros nomes que o OptiScaler pode usar (`winmm.dll`, `version.dll` e assim por diante), o instalador grava
o ajuste no prefixo do Proton do próprio jogo, só para aquele executável, e a desinstalação desfaz. Ele nunca mexe nos
arquivos da Steam. Depois de instalar, a página do jogo diz **Nada para configurar no launcher**. Quando ele não consegue
ajustar o prefixo (o jogo nunca foi aberto com o Proton, ou roda no Wine puro em outro launcher), a página diz **Falta um
passo: as opções de inicialização** e mostra a linha para copiar, com o lugar dela na Steam, no Heroic, no Lutris ou no Bottles. Na Steam ela é assim:

```
WINEDLLOVERRIDES="dxgi=n,b" %command%
```

Se você já tem opções de inicialização, mantenha-as e deixe um só `%command%` na linha.
Um jogo abrindo com o OptiScaler e sem opção de inicialização foi visto numa instalação de verdade com Steam + GE-Proton,
com `dxgi.dll`; o ajuste do prefixo para os outros nomes passa no autoteste do instalador.

A primeira abertura compila shaders: espere alguns engasgos ou a imagem parada no primeiro minuto. Cada jogo tem o próprio
cache, então isso acontece uma vez por jogo.

Não use o `PROTON_USE_OPTISCALER` do GE-Proton: ele carrega outro OptiScaler por cima do nosso. Deixe o `PROTON_FSR4_UPGRADE`
desligado também; os dois juntos não foram testados.

**Para atualizar ou remover**, use a mesma página do jogo. A desinstalação devolve os arquivos do jogo e o ajuste do
prefixo ao que eram. Se você colou a opção de inicialização, apague-a no launcher.

**O próprio instalador**: nas Configurações há um botão que o coloca no menu de aplicativos. Ele se atualiza no lugar
(confere a assinatura do arquivo novo e o testa uma vez antes de trocar). Os dados dele ficam em
`~/.local/share/AmdNrInstaller`.

### Se algo estiver errado: o autoteste

```
./OpenNR-Installer --self-test
```

Ele cria um jogo de mentira numa pasta temporária, instala, atualiza, repara e desinstala nele, confere que cada byte, nome,
permissão e link voltou ao que era, e escreve um relatório. Não toca nos seus jogos. Mande o relatório junto com o seu
problema. Ele passou (25 de 25 verificações) no Ubuntu 26.04, com e sem a biblioteca ICU do sistema.

### À mão

Só se o instalador não der conta do seu jogo. O NR do mochizuki não está coberto aqui.

1. Faça backup da pasta com o `.exe` do jogo e tire qualquer outra `dxgi.dll` (ReShade, outro mod).
2. Descompacte ao lado do `.exe` os zips das releases do [OptiScaler](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/releases),
   do [OpenSR](https://github.com/OpenNeuralRendering/OpenSR/releases), do [OpenRR](https://github.com/OpenNeuralRendering/OpenRR/releases) e
   do [OpenFG](https://github.com/OpenNeuralRendering/OpenFG/releases). Renomeie `OptiScaler.dll` para `dxgi.dll`.
3. No `OptiScaler.ini`: `[OpenSR] Enabled=true`, `[OpenNR-RR] Enabled=true` e, para o OpenFG, `[FrameGen] FGInput=dlssg` e
   `FGOutput=openfg`. Com `dxgi.dll` não é preciso opção de inicialização; com outro nome, use a linha acima com esse nome.

Para desfazer, apague esses arquivos. O "Verificar integridade" da Steam não apaga arquivos a mais.

## O que funciona

"Em jogo" quer dizer que alguém jogou com aquilo no Linux, sempre numa RX 9070 XT, com os nossos pacotes de teste anteriores ou com esta versão.

| Parte | Estado no Linux |
|---|---|
| OpenSR K, L, M | Em jogo: Cyberpunk 2077, também com esta versão |
| OpenRR | Em jogo: Cyberpunk 2077, também com esta versão |
| OpenFG | Em jogo: Cyberpunk 2077, 2X a 6X |
| NR do mochizuki | Em jogo: Cyberpunk 2077 com esta versão, também sobre a imagem denoised do OpenRR; Batman: Arkham City, pelo Thiago Fraga, com a build dele |
| Overlay de hardware (GPU, CPU, RAM) e capturas na sua pasta Imagens | Novo nesta versão. No Cyberpunk 2077 o log mostra os sensores da GPU achados e as capturas gravadas |
| Anti-Lag 2 | O Proton fornece; o padrão é o LatencyFleX 2 |
| O instalador | O autoteste passou no Ubuntu 26.04 (WSL2). Instalação, jogo abrindo sem opção de inicialização e desinstalação: Cyberpunk 2077 na Steam + GE-Proton (CachyOS, Mesa 26.3.2), com esta versão |

Ambientes que rodaram o Cyberpunk 2077: Mesa 26.2.8; Mesa 26.3.1 com GE-Proton 11-16 (CachyOS); Mesa 26.3.2 (Arch); Mesa 26.3.2 com GE-Proton (CachyOS, esta versão).

Tempo de GPU, RX 9070 XT, 1080p Quality. Numa RX 9000 o instalador acrescenta conjuntos de kernels feitos para o compilador
do Mesa (`opensr\radv\` e `opennr-rr\shaders-radv\`); os números do Linux são com eles:

| | Linux (Mesa 26.3.1) | Windows |
|---|---|---|
| OpenSR K / L / M, fora de jogo | 0,72 / 1,84 / 1,27 ms | 0,71 / 1,73 / 1,17 ms |
| OpenRR, Cyberpunk 2077 (não é a mesma cena) | 2,85 ms | 2,63 ms |

Os números do Windows são desta versão, em que o L e o M guardam o histórico em texturas na RX 9000; os do Linux são de
uma build de teste anterior. Pelo Proton o L e o M guardam o histórico em buffers, como diz o `opensr.log`.

As RX 7000 e RX 6000 não têm conjuntos assim nesta versão, então espere que fiquem mais lentas que no Windows.

## O que não funciona

- **danielblnc e lmxxf**: precisam do HIP, que o Proton não tem. Use o mochizuki para o NR.
- **NR foveated** fica desligado no Linux por enquanto. A causa do brilho pulsando foi corrigida, mas ainda não foi jogado.
- **Rota ReShade** do instalador, a saída **Flip Meter** e a escolha de **Compiler** do OpenRR: só no Windows.
- **Capturas em HDR** são salvas só em PNG.

Problemas conhecidos:

- **Os tempos de quadro são menos estáveis que no Windows**, principalmente com geração de quadros. Estamos investigando.
- **Pontos pretos no chão no Cyberpunk 2077** com ray tracing: um testador vê, outros não. A causa não é conhecida.
- **Uma queda ao trocar para 4K** no Cyberpunk 2077, vista uma vez.
- **As imagens são muito próximas das do Windows, nem sempre idênticas**: o Mesa compila os shaders com outro compilador.

Nunca testados no Linux: RX 7000, RX 6000, RX 9060, jogos DX11, DX10 e Vulkan, HDR, jogos fora da Steam. Jogos de 32 bits
também não: o instalador avisa na página do jogo. Só um foi visto rodando no Linux (Batman: Arkham City), por um testador e com
uma build dele, não com esta.

## Relatar um problema

Use **Reportar um problema** na página do jogo: no Linux o zip leva também os dados da sua distribuição, do Mesa e do Proton,
e o log do Proton quando existe. Poste no nosso Discord e diga que é no Linux. Se juntar os arquivos à mão, mande:

1. A sua placa, a distribuição, a versão do Mesa (`vulkaninfo --summary | grep driverInfo`) e a do Proton.
2. Quais módulos estavam ligados, o que você viu e quando.
3. Da pasta com a `dxgi.dll`: `OptiScaler.log`, `OptiScaler.previous.log` se existir, `opensr.log`, `opennr_rr.log` e
   `mochizuki_nr.log`. Se o `OptiScaler.log` não estiver lá, ponha `LogToFile=true` em `[Log]` no `OptiScaler.ini`.
4. Se o jogo não abre, o log do Proton. Ponha `PROTON_LOG=1` antes de `%command%`, abra o jogo uma vez e mande o
   `~/steam-<appid>.log`. Tire depois: ele deixa o jogo mais lento.
5. Se a tela congelou: `sudo dmesg | grep -i amdgpu | tail -n 80`
6. Se o problema é o instalador: o relatório do `./OpenNR-Installer --self-test`.

Copie os logs antes de abrir o jogo de novo: cada abertura grava novos, e só um `OptiScaler.log` grande é guardado, como
`OptiScaler.previous.log`. Eles podem ter o seu nome de usuário do Linux nos caminhos, então confira antes de postar.
