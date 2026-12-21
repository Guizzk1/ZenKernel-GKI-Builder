# ZenKernel GKI Builder

Build automatizado do ZenKernel para o Moto G73 5G com Stock ROM.

O builder sincroniza o Android Common Kernel, integra KSUN + SUSFS — e,
opcionalmente, o port stealth do Paradise —, compila o `Image` ARM64 e o
empacota com o instalador
[AnyKernel3-ZenKernel](https://github.com/Guizzk1/AnyKernel3-ZenKernel/tree/gki-2.0).

## Alvo

- Android 12 GKI oficial mais recente
- Kernel 5.10.269, branch de release `android12-5.10-2026-10`
- Fontes: `kernel/common`, com o manifest oficial `common-android12-5.10-2026-10`
- Variante normal, com verificação padrão de compatibilidade dos módulos

## Recursos

- [KernelSU Next](https://github.com/pershoot/KernelSU-Next), sempre a partir do HEAD da branch `dev-susfs`
- [SUSFS](https://gitlab.com/simonpunk/susfs4ksu), branch `gki-android12-5.10`
- Paradise (opcional, `With Paradise`): port built-in e stealth em
  [`.github/actions/paradise`](.github/actions/paradise), sem device node,
  sysfs, proc ou logs; o canal é um fd de inode anônimo `[eventpoll]`

Nenhum patch adicional de rede ou desempenho é aplicado.
Os patches de integração vêm da mesma revisão do SUSFS que fornece `susfs.c`
e seus headers. Não são reaplicados patches antigos já incorporados pelo
fork pershoot. Consulte [PATCHES.md](PATCHES.md) para a correção das ferramentas
de compilação baseada no WildKernel.

## Paradise (opcional)

O port do Paradise é selecionado no `workflow_dispatch` em **Paradise**:
`Without Paradise` (padrão) ou `With Paradise`. A escolha é propagada por
`prepare.yml` → `build.yml`; somente `With Paradise` executa a action
`.github/actions/paradise`, depois do SUSFS e antes do `clean-kernel-flags`.

A action copia `kernel/paradise/` e `include/uapi/linux/paradise_uapi.h` para
`kernel/common`, acrescenta `obj-y += paradise/` em `kernel/Makefile` e ativa em
`gki_defconfig`, via `set-kernel-config`:

- `CONFIG_ARM64_PTR_AUTH=y` (TLS/PAC)
- `CONFIG_PERF_EVENTS=y` (hw breakpoints via perf)
- `CONFIG_INPUT=y` (touch)

`CONFIG_KPROBES=y` e `CONFIG_KALLSYMS_ALL=y` já constam no `gki_defconfig`.
O port é built-in, sem símbolo de Kconfig, sem módulo e sem `vermagic`.

### Canal stealth

Não há `/dev/paradise`, atributo sysfs, entrada em `/proc` nem `printk`/`pr_*`/
`dev_*` no código ativo. Um kprobe em `__arm64_sys_reboot` reconhece
`syscall(0x8e, 0x7a3b9c4d, 0x2f8e1d6b, 0, &fd)`, agenda `task_work` para
instalar no processo um fd de inode anônimo exibido como `[eventpoll]` e
escreve o número em `fd`; o handler real do reboot continua rodando e o syscall
retorna erro (`-EPERM` sem `CAP_SYS_BOOT`, `-EINVAL` como root) sem rebootar o
aparelho. O handshake é fiel ao `.ko` original: sem gate de UID no kernel, sem
pular/alterar `regs` e sem validar o terceiro argumento (`cmd`); o app exige
root no aparelho para usar o canal. O restante do port usa kprobes best-effort
em `__arm64_sys_sendto` (gyro) e `__udp_enqueue_schedule_skb` (captura UDP), além de
`input_class` (touch), perf breakpoints (HWBP), `access_remote_vm` (memória) e
`smp_call_function_single` (IPI/amostrador).

Capacidades expostas: processos/memória, TLS/PAC, touch multi-toque (protocolo
B), gyro, HWBP, PTEBP/clonebp (estado), IPI + amostrador, captura UDP e overlay
MediaTek (somente contrato de caps).

### Limitações do port

- Overlay: `zen_mtk_ovl` mantém a ABI de `PARADISE_IOC_MSM_*`, mas sem a árvore
  vendor `mtk-drm` no GKI; `caps.features = 0` e as operações de overlay
  retornam `-EOPNOTSUPP`.
- PTEBP/clonebp: a máquina de estados, configuração, registros e
  `zen_exec_trap()` existem, mas o GKI 5.10 não tem hook em
  `arch/arm64/mm/fault.c`; os traps não são instalados até que o alvo seja
  ligado nesse caminho de falha.
- SVE não é suportado na captura de FP/registros (somente Q0–Q31 NEON).
- UDP: o ring de 4096 × 2088 bytes (~8,55 MB) é alocado no primeiro `UDP_INIT`
  e permanece alocado após `UDP_STOP`/release.
- HWBP/PTEBP: registros densos, no máximo 256 por ponto; cada ponto mantém um
  array `rec` pré-alocado de 256 × 848 bytes (~212 KB) após o primeiro uso.
- ABI: `paradise_uapi.h` preserva os layouts públicos de `paradise_api.h`; o
  ABI `'P'` com numeração privada continua disponível para clientes
  recompilados contra o header. Para o app existente, `zen_compat.c` traduz os
  ioctls legados dos tipos `'W'`, `'I'` e `'K'` usados pela
  `libparadise_api.a` pré-compilada (processos/memória, TLS/PAC, touch, gyro,
  HWBP/PTEBP/clonebp, IPI, UDP e overlay) para os handlers internos. O teste de
  referência está em `.github/actions/paradise/userspace/paradise_test.c`.

## Compilar

Em **Actions → Build ZenKernel → Run workflow**, mantenha **KSUN+SUSFS** e
escolha **Paradise** como `Without Paradise` (padrão) ou `With Paradise`.
O modo **Action** gera um artefato; **Pre-Release** e **Release** também
publicam o ZIP original em Releases após o build passar.

Kernel, KSUN e SUSFS usam as branches atuais por padrão. O campo opcional
`susfs_commit` aceita um SHA completo para reproduzir uma revisão específica.
O resumo registra os commits efetivamente usados, inclusive o do SUSFS.
Pull requests que alteram `.github/` também executam a compilação, sem publicar
uma release.

Fontes verificadas em 17 de dezembro de 2026:

| Componente | Versão / referência |
| --- | --- |
| Android 12 GKI 5.10 | 5.10.269, branch `android12-5.10-2026-10` (respin mais recente: 26 nov 2026) |
| pershoot KernelSU Next | HEAD atual de `dev-susfs`; SHA exato registrado em cada build |
| SUSFS | v2.4.0, branch `gki-android12-5.10`; SHA exato registrado em cada build |

O workflow acompanha o HEAD dessas branches e registra os commits realmente
usados. O build automatizado valida a compilação, a configuração `.config`,
o `kernelrelease` e o ZIP gerado. A compilação não verifica o
boot no aparelho.

## Saída

Cada build publica somente um ZIP flashável no formato:

```text
ZenKernel-<versão-real>-android12-<AAAA-MM>-KSUN<versão>-SUSFS<versão>.zip
ZenKernel-<versão-real>-android12-<AAAA-MM>-KSUN<versão>-SUSFS<versão>-Paradise.zip
```

O sufixo `-Paradise` é aplicado somente com **With Paradise** (também no nome
do artefato). A versão real é lida de `kernel/common/Makefile`, e o resumo
registra o `kernelrelease` compilado, os commits usados e o SHA-256 do ZIP.
O resumo do build e as notas de release registram a escolha em uma linha
separada `Paradise` (`With Paradise` ou `Without Paradise`); a linha
`Feature Set` permanece `KSUN+SUSFS`.
Ao baixar o artefato pelo Actions, extraia o ZIP do artefato e use o
`ZenKernel-*.zip` contido nele. Releases disponibilizam esse arquivo diretamente.
A publicação preserva os bytes e permissões do ZIP criado no build e verifica
seu SHA-256, sem reempacotar o instalador.

O build verifica os recursos solicitados na `.config` gerada, mantém
`CONFIG_MODVERSIONS=y`, usa páginas de 4 KiB e falha se houver patches rejeitados.
Em caso de falha de compilação, os logs e a configuração ficam disponíveis
no artefato `android12-5.10-build-diagnostics`.

## Créditos

- KernelSU Next: pershoot e contribuidores do KernelSU Next
- SUSFS: simonpunk
- AnyKernel3: osm0sis e contribuidores do AnyKernel3
- Referência de integração e compatibilidade: WildKernels

## Aviso

Desbloquear o bootloader e instalar kernels personalizados envolve risco. Faça
backup do boot original e confirme a compatibilidade antes de aplicar o ZIP.
