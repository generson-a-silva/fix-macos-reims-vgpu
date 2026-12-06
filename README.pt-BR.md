# fix-macos-reims-vgpu

[English](README.md) | **Português**

Camada Vulkan que permite rodar o macOS como convidado em **placas NVIDIA Pascal** (testado em uma GTX 1050 Ti) através do [reims-vgpu](https://github.com/steelbrain/reims-vgpu). Sem ela, o macOS instala normalmente, mas a tela fica preta no Assistente de Configuração. Somente com a primeira correção, a área de trabalho aparece, mas com piscadas (flicker).

A camada se chama `VK_LAYER_reims_pascal_fix`, e os arquivos, configurações e mensagens de log usam o prefixo `reims-pascal-fix`.

Artigo completo, com toda a investigação: https://genersonsilva.com.br/artigos/macos-vm-gtx-1050-ti/

## Contexto

O reims-vgpu adiciona ao QEMU um dispositivo chamado `apple-gfx-pci`, que o macOS reconhece através do seu próprio driver de GPU paravirtual (AppleParavirtGPU). Os comandos Metal enviados pelo sistema convidado são traduzidos para Vulkan no hospedeiro pelo runtime [metal2vulkan](https://github.com/steelbrain/metal2vulkan). Em placas AMD (driver RADV) e no lavapipe (renderização por software), isso funciona sem ajustes. No entanto, em uma GTX 1050 Ti com o driver 580, surgiram dois problemas.

### 1. Tela preta no Assistente de Configuração

O sistema está funcionando, pois o VoiceOver fala e o cursor se move, mas nada além disso é desenhado.

O metal2vulkan tem dois caminhos para lidar com texturas que ficam na memória do convidado e que são importadas no hospedeiro com `VK_EXT_external_memory_host`:

- **caminho linear:** quando o driver oferece a extensão `VK_NV_linear_color_attachment`, a renderização é feita direto em imagens lineares sobre a memória importada;
- **caminho sombreado:** caso contrário, a renderização é feita em uma imagem comum, a "sombra", e os dados são copiados para ela antes de cada uso e de volta depois de cada escrita.

O driver da NVIDIA oferece essa extensão na Pascal, então o caminho linear é escolhido, e nesse hardware ele não gera imagem. Já o RADV e o lavapipe não têm a extensão, usam o caminho sombreado e mostram a tela normalmente. Foi essa diferença que apontou a causa.

**Correção 1:** esconder `VK_NV_linear_color_attachment` da lista de extensões do dispositivo. Com isso, o metal2vulkan passa a usar o caminho sombreado e o Assistente de Configuração aparece.

### 2. Flicker

Com a tela funcionando, algumas regiões piscam por um quadro, mostrando conteúdo antigo ou vazio. O problema aparece com facilidade ao clicar na área de trabalho depois de reproduzir um vídeo, e também durante a inicialização. Ocorre a 60 Hz e piora a 120 Hz.

A NVIDIA oferece 16 filas gráficas paralelas em uma única família; o RADV e o lavapipe oferecem uma, e nunca mostraram o flicker. Com mais de uma fila, o convidado também trava às vezes: o reims-vgpu registra `waiter N waited 2s for stamp ...` com comandos pendentes, e o convidado pode congelar. Nenhum dos dois problemas apareceu com uma única fila.

A causa provável é uma corrida entre filas. No caminho sombreado, a textura onde o convidado desenha e a textura que o hospedeiro apresenta são objetos diferentes do runtime, porém sobre a mesma memória, e o trabalho distribuído entre filas paralelas pode não ficar ordenado em relação a essa memória; assim, o hospedeiro pode ler a memória antes de a cópia de volta da sombra terminar. **Isso não está provado:** a validação de sincronização da Khronos (1.4.341), rodada com e sem a fila única enquanto o flicker era reproduzido, não apontou conflito em imagens nem entre filas. Ela não enxerga acessos feitos fora do Vulkan, como o processador do convidado escrevendo nas mesmas páginas, então a corrida pode estar aí.

**Correção 2:** informar `queueCount = 1` em `vkGetPhysicalDeviceQueueFamilyProperties` e nas variantes `2`/`2KHR`. Tudo passa a rodar numa única fila, e tanto o flicker quanto os travamentos desaparecem.

### 3. Modo de apresentação FIFO (opcional)

A camada também pode tirar o modo `MAILBOX` da lista de modos de apresentação, fazendo a janela do QEMU usar FIFO, que é sincronizado com a taxa de atualização da tela. Essa foi a primeira hipótese testada para o flicker e, sozinha, **não** resolveu. No entanto, ela foi mantida na configuração final, que está em uso no dia a dia. No KDE Plasma com o driver 580 o MAILBOX nem é oferecido; já no GNOME é, e lá o FIFO fez diferença: com MAILBOX, o MotionMark mediu a taxa de quadros do convidado pela metade (45 fps em vez de 90 fps; veja [Limitações conhecidas](#limitações-conhecidas)).

Outras tentativas que não fizeram diferença no flicker:
- forçar o modo FIFO;
- trocar os carregamentos `DontCare` por `Load` no metal2vulkan;
- copiar sempre a textura sombra inteira de volta.

## Ambiente testado

| | |
|---|---|
| CPU | Intel Xeon E5-2680 v4 (Broadwell-EP) |
| GPU | NVIDIA GeForce GTX 1050 Ti (Pascal), driver 580 |
| Hospedeiros | Ubuntu 26.04 (GNOME, Wayland) e distribuição baseada no Manjaro (KDE Plasma, Wayland) |
| Convidado | macOS 15.7 (24H241) |
| reims-vgpu | `c099dd5a`, metal2vulkan `720ef1ce` |
| Execução da VM | [OSX-REIMS](https://www.osx-reims.com) 0.6.0 no Ubuntu; linha de comando do QEMU na distribuição baseada no Manjaro |
| Versão da camada | 1.1.0, testada na VM real pelo OSX-REIMS (tela cheia, Wayland, binário original do QEMU) e numa VM de teste sobre overlays descartáveis (teste de fumaça, validação de sincronização, MotionMark) |

Outras placas Pascal devem ter o mesmo comportamento, pois tanto a extensão quanto a quantidade de filas vêm do driver, mas isso não foi testado. Placas Turing ou mais novas também não foram testadas.

A máquina virtual do macOS foi instalada e executada com o [OSX-REIMS](https://www.osx-reims.com), projeto do Universo Hackintosh que reúne o reims-vgpu e uma VM do macOS já configurada no Ubuntu. A camada não depende dele, pois funciona com qualquer QEMU iniciado com o dispositivo `apple-gfx-pci` do reims-vgpu, e também foi testada dessa forma.

## Instalação

Requisitos: `gcc`, `make` e o carregador Vulkan (vulkan-icd-loader). Não é preciso ter os cabeçalhos do Vulkan.

```bash
git clone https://github.com/generson-a-silva/fix-macos-reims-vgpu.git
cd fix-macos-reims-vgpu
./install.sh
```

Esse comando instala a camada para o usuário atual, em `~/.local/share/vulkan/implicit_layer.d`, com as três correções ligadas. Outras opções:

```bash
./install.sh --extension-only   # somente a correção 1
./install.sh --on-demand        # carrega a camada só quando REIMS_PASCAL_FIX_ENABLE=1 existir
sudo ./install.sh --system      # para todos os usuários, em /etc/vulkan/implicit_layer.d
./uninstall.sh                  # remove (com sudo, remove também a instalação do sistema)
```

Depois, basta iniciar a VM normalmente. A saída do QEMU deve mostrar:

```
reims-pascal-fix 1.1.0: hide=VK_NV_linear_color_attachment single-queue=on fifo=on
reims-pascal-fix: hiding VK_NV_linear_color_attachment
```

A primeira linha mostra as correções ativas; a segunda confirma que o driver ofereceu a extensão e que a camada a removeu. Fora do QEMU, a camada não imprime nada.

O `--on-demand` instala um manifest com `enable_environment`, e assim o carregador do Vulkan só carrega a camada em processos iniciados com `REIMS_PASCAL_FIX_ENABLE=1`. Todos os outros programas rodam sem ela. Use esse modo com um script de inicialização próprio; o OSX-REIMS precisa do modo padrão, porque não dá para mudar o ambiente dele.

## Configuração

Por padrão, a camada só age em processos com nome `qemu-system*`, ou seja, jogos e outros programas Vulkan não são afetados.

| Correção | Arquivo (lido só pelo QEMU) | Variável de ambiente (qualquer processo) |
|---|---|---|
| esconder extensões | sempre ligada no QEMU | `REIMS_PASCAL_FIX_HIDE_EXTENSIONS=VK_ext_a,VK_ext_b` |
| fila única | `~/.config/reims-pascal-fix/single-queue` (arquivo vazio) | `REIMS_PASCAL_FIX_SINGLE_QUEUE=1` (ou `0` para desligar) |
| FIFO | `~/.config/reims-pascal-fix/present-mode` contendo `fifo` | `REIMS_PASCAL_FIX_PRESENT_MODE=fifo` |
| desligar a camada | | `REIMS_PASCAL_FIX_DISABLE=1` |

Quando os arquivos do usuário não existem, são usados os arquivos em `/etc/reims-pascal-fix/`.

## Como funciona

O arquivo `src/reims_pascal_fix.c` tem cerca de 500 linhas de C e não usa os cabeçalhos do Vulkan; somente os tipos necessários para a cadeia de chamadas são declarados manualmente. O estado fica guardado por instância e por dispositivo, com o ponteiro de despacho do handle como chave e protegido por um mutex, então várias instâncias e dispositivos podem existir ao mesmo tempo. O código e os comentários estão em inglês.

Ele se conecta ao carregador pelas estruturas `VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO` e `LOADER_DEVICE_CREATE_INFO` e intercepta somente:

- `vkEnumerateDeviceExtensionProperties` (correção 1);
- `vkGetPhysicalDeviceQueueFamilyProperties`, `...2` e `...2KHR` (correção 2);
- `vkGetPhysicalDeviceSurfacePresentModesKHR`, `...PresentModes2EXT` e a lista de modos compatíveis de `vkGetPhysicalDeviceSurfaceCapabilities2KHR` (correção 3);
- `vkCreateDevice` (remove uma extensão escondida se alguém a ativar mesmo assim), `vkDestroyInstance` e `vkDestroyDevice` (controle interno).

Todo o resto vai direto para a próxima camada ou para o driver.

## Testes

### Verificação rápida, sem VM

Renomeie uma cópia do `vulkaninfo` para que a camada a trate como o QEMU:

```sh
cp "$(command -v vulkaninfo)" /tmp/qemu-system-test
/tmp/qemu-system-test --summary 2>&1 | grep reims-pascal-fix   # as três correções
vulkaninfo --summary 2>&1 | grep -c reims-pascal-fix           # 0: em silêncio fora do QEMU
```

### Testes unitários

```sh
make test
```

Compila a camada com `-Wall -Wextra -Werror` e roda o `tests/check.sh`, com um `HOME` temporário, para não envolver uma cópia já instalada:

- `tests/multi-instance.c` mantém duas instâncias e dois dispositivos vivos, destrói primeiro o mais novo e continua usando o mais antigo; depois, cria e destrói instâncias em duas threads. Roda com as correções forçadas por variáveis, sem variáveis (nada pode mudar) e com `REIMS_PASCAL_FIX_DISABLE=1`.
- `vulkaninfo`, normal e renomeado para `qemu-system-test`: as correções e a linha de status dentro, nada fora.

### Teste de fumaça com o macOS de verdade

Depois de qualquer atualização (driver, reims-vgpu, a camada), a pergunta é simples: o macOS ainda chega à tela de login? Dá para automatizar pelo socket QMP do QEMU, sem janela:

1. Inicie a VM sobre overlays qcow2 descartáveis (`qemu-img create -f qcow2 -b <disco> -F qcow2 overlay.qcow2`), com `-display none`, `REIMS_VGPU_WINDOW=0` e `-qmp unix:qmp.sock,server=on,wait=off`.
2. A cada 15 s, capture a tela com `screendump` pelo QMP.
3. **Aprove** quando duas capturas seguidas parecerem a tela de login; **reprove** se isso não acontecer em 6 minutos. Encerre com o comando `quit` do QMP.

Contar pixels não pretos não basta: a tela de boot da EFI (cinza, com a maçã) é 100% não preta. Comparar cada captura com uma captura de referência da tela de login funciona bem. RMSE medido (`compare -metric RMSE` do ImageMagick, normalizado, em 480×270) contra a referência:

| Tela | Amostras não pretas | RMSE |
|---|---|---|
| login | 99% | 0,03 |
| tela preta (problema 1) | 0% | 0,23 |
| boot da EFI | 100% | 0,59 |

O limite de 0,12 separa as três. O teste também precisa **reprovar** com `REIMS_PASCAL_FIX_DISABLE=1`; caso contrário, ele não prova nada.

## Limitações conhecidas

- **Não é uma correção definitiva.** São contornos; a correção de verdade deve ser feita no metal2vulkan, seja no caminho linear da Pascal, seja na sincronização entre filas para memória compartilhada.
- **Custo de desempenho.** Medido com o MotionMark 1.3.2 no Safari, 3 execuções por configuração, na VM de teste (GNOME Wayland, monitor de 120 Hz, convidado em 1920×1080):

  | Configuração | Pontuações | Média ± desvio | Taxa-alvo |
  |---|---|---|---|
  | todas as correções | 196,48 · 220,13 · 216,85 | 211,15 ± 12,81 | 90 fps |
  | sem fila única | 221,06 · 212,67 · 217,14 | 216,96 ± 4,20 | 90 fps |
  | sem FIFO | 496,33 · 525,38 · 537,42 | 519,71 ± 21,12 | 45 fps |

  O custo da fila única fica dentro do ruído: não é mensurável. As pontuações sem FIFO **não são comparáveis**: o MotionMark escolhe a taxa-alvo pela cadência de quadros do navegador e pontua a complexidade sustentada nela. Sem FIFO, a cadência medida caiu à metade (45 fps), e a meta mais baixa gera números maiores. O FIFO não custa nada e mantém a taxa de quadros.
- **O rasgo na inicialização continua.** Antes de o driver paravirtual carregar, o framebuffer da EFI aparece com um rasgo na diagonal. Isso não tem relação com a camada e é apenas visual.
- **`VK_EXT_external_memory_host` é obrigatória.** Ao escondê-la, o runtime aborta, pois não existe caminho só com dma-buf.

## Como foi feito

A investigação e as correções foram feitas com a ajuda do Claude, pelo aplicativo Claude Desktop, depois de várias horas de investigação e testes diversos. Entre eles, a comparação entre o driver da NVIDIA e o lavapipe, a leitura do código do metal2vulkan, a análise quadro a quadro de gravações da tela e hipóteses que acabaram descartadas (FIFO, carregamentos `DontCare`, cópia completa da sombra) até chegar na fila única. Cada correção foi testada na VM real antes de ser mantida.

## Créditos

- O [reims-vgpu](https://github.com/steelbrain/reims-vgpu) e o [metal2vulkan](https://github.com/steelbrain/metal2vulkan), do steelbrain, fazem todo o trabalho pesado.
- O [OSX-REIMS](https://www.osx-reims.com), do Universo Hackintosh, usado para instalar e executar a VM do macOS já configurada nestes testes.
- Este repositório contém apenas a camada e as anotações de como os problemas foram encontrados. Ele não tem vínculo com o reims-vgpu, o OSX-REIMS ou o Universo Hackintosh.

## Licença

MIT. Veja o arquivo [LICENSE](LICENSE).
