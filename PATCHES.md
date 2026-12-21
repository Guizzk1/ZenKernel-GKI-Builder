# Patches utilizados

KSUN + SUSFS são sempre integrados ao Android 12 / 5.10 LTS. O port stealth do
Paradise é opcional e só é instalado com **With Paradise**.

## SUSFS

O patch `50_add_susfs_in_gki-android12-5.10.patch`, `fs/susfs.c` e os
headers são lidos do mesmo checkout da branch `gki-android12-5.10` de
<https://gitlab.com/simonpunk/susfs4ksu>. O build testa todos os hunks com
`--fuzz=0` antes de aplicar o patch e registra a revisão usada.

O fork <https://github.com/pershoot/KernelSU-Next/tree/dev-susfs> já traz
a integração do lado do KSUN. O antigo `static.patch` foi removido porque
suas declarações `static` já foram substituídas por `SUSFS_EXPORT` upstream;
reaplicá-lo no commit `feb0f83b` falhava com `Hunk #1 FAILED at 35`.
O Kbuild atual também já removeu o bloqueio de configuração durante `mrproper`;
não é necessário reaplicar a adaptação antiga do WildKernel.

## Paradise (opcional)

Com **With Paradise**, `.github/actions/paradise/action.yml` instala o port
stealth por cópia direta de arquivos na árvore, sem aplicar um arquivo de
patch:

- copia `kernel/paradise/` (`Makefile`, `zen_common.h` e os `zen_*.c`) e
  `include/uapi/linux/paradise_uapi.h` para `kernel/common`;
- acrescenta `obj-y += paradise/` em `kernel/common/kernel/Makefile` (built-in,
  sem símbolo de Kconfig);
- ativa `CONFIG_ARM64_PTR_AUTH=y`, `CONFIG_PERF_EVENTS=y` e `CONFIG_INPUT=y`
  via `set-kernel-config` (`CONFIG_KPROBES=y` e `CONFIG_KALLSYMS_ALL=y` já
  estão no `gki_defconfig`).

O padrão do workflow é `Without Paradise`, que não instala nada. Com
`With Paradise`, o ZIP e o artefato recebem o sufixo `-Paradise`, e o resumo do
build e as notas de release registram `Paradise: With Paradise` em uma linha
separada; `Feature Set` permanece `KSUN+SUSFS`.

O port não edita call-sites nem `arch/arm64/mm/fault.c`: o canal e o gyro usam
kprobes (`__arm64_sys_reboot`, `__arm64_sys_sendto`), a captura UDP usa kprobe em
`__udp_enqueue_schedule_skb`, o touch localiza o dispositivo por `input_class`,
HWBP usa perf breakpoints e memória usa `access_remote_vm`. Não há device node,
sysfs, proc, logs ou metadata de módulo. O handshake do canal segue o `.ko`
original: valida os dois magics e o ponteiro `&fd`, agenda `task_work` sem pular
nem alterar a syscall de reboot e não aplica gate de UID no kernel.

A configuração de ioctls `'P'` e os layouts públicos ficam em
`include/uapi/linux/paradise_uapi.h`. Para manter o app existente funcionando,
`zen_compat.c` também traduz em fio a ABI legada dos tipos `'W'`, `'I'` e `'K'`
usada pela `libparadise_api.a` pré-compilada (processos/memória, TLS/PAC,
touch, gyro, HWBP/PTEBP/clonebp, IPI, UDP e overlay), sem alterar a ABI `'P'`.
Clientes recompilados podem usar diretamente o header do port.

Limitações principais: o overlay MediaTek só expõe `GET_CAPS` (`features = 0` e
`-EOPNOTSUPP` nas demais operações); PTEBP/clonebp mantêm estado/records mas não
instalam traps PTE até existir hook em `arch/arm64/mm/fault.c`; SVE não é
suportado; o ring UDP (~8,55 MB) fica alocado após o primeiro uso; e os records
densos de HWBP/PTEBP são limitados a 256 por ponto (~212 KB pré-alocados por
ponto). Detalhes no [README.md](README.md).

## Compatibilidade das ferramentas de compilação

`resolve-btfids-host-flags.patch` vem de
[WildKernels/GKI_KernelSU_SUSFS, revisão e0ecd612](https://github.com/WildKernels/GKI_KernelSU_SUSFS/blob/e0ecd61219baaa0c3eae821246e31136302fd0dc/.github/actions/btf/patches/0002-resolve_btfids-inherit-host-linker-flags.patch).
Ele transmite os flags de compilação e link do host ao `resolve_btfids` e
ao libbpf, preservando o sysroot e o linker do toolchain GKI. Não habilita
BTF nem acrescenta um recurso ao kernel.

O patch é aplicado estritamente ou reconhecido como já integrado. Se o
contexto mudar, o build falha para permitir sua atualização explícita.
Patches de outros kernels, versões antigas de SUSFS e recursos extras
do WildKernel não são aplicados.
