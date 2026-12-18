# RedHAT++ 수신 커널

현재 연구 버전 하나를 보관한다. 일반 동적 제어(G), Zero 기본 동작(H), Zero 확장(I)이 한 소스에 함께 들어 있다. `include/`와 `net/` 아래 경로는 Linux 소스 루트를 기준으로 한다.

## 패치 적용 전 확인

[patches/redhat++.patch](patches/redhat++.patch)는 로컬 Linux **6.8.0** 원본에 RedHAT++ 변경을 이식한 단일 Git 패치다. 기존 파일 9개를 수정하고 전용 파일 8개를 추가한다. 기준 아카이브 `linux-6.8.tar.xz`의 SHA-256은 다음과 같다.

```text
c969dea4e8bb6be991bbf7c010ba0e0a5643a3a8d8fb0a2aaa053406f1e965f3
```

12월 실험 커널의 릴리스 표기는 `6.8.12-LEO-rwndv4+`였다. 해당 커널의 수정 전 트리와 실제 .config는 확보되지 않았다. 다음 차이를 염두에 둔다.

- 기존 수신자 소스 16개는 원래 내용을 보존했다. 이 중 공용 TCP 파일에는 6.8.0과 다른 일반 TCP 코드도 들어 있다. 패치는 RedHAT++와 무관한 버전 차이를 제외하므로 적용 결과의 공용 파일 전체가 보관본과 바이트 단위로 일치하지는 않는다.
- 기존 `tcp.h`는 `include/net/tcp.h`다. 이와 별개로 누락됐던 [include/linux/tcp.h](include/linux/tcp.h)는 6.8.0에서 재구성했다. 컨트롤러 헤더와 `struct tcp_sock`에 필요한 `leo_state`, `leo_post_ho_quickack`을 추가했다. 원격 장비의 정확한 필드 배치와 형식은 실제 커널 트리에서 대조한다.
- 보관본의 `tcp_ipv4.c`에 맞춰 새 네트워크 네임스페이스의 `tcp_shrink_window` 기본값 변경(0 → 1)도 포함했다. 일반 연결의 비교 조건에 영향을 줄 수 있으므로 실험 시 실제 값을 기록한다.
- 실제 커널 설정을 확보하면 `configs/kernel.config`에 보관한다. 현재 `configs/`는 자리만 마련했다.

## 적용 방법

수정하지 않은 Linux 소스의 별도 작업 트리에서 실행한다. 아래 첫 줄의 경로는 실제 저장 위치로 바꾼다. 전체 보관본 복사와 패치 적용을 중복 수행하지 않는다.

```bash
PATCH=/absolute/path/to/receiver/kernel/patches/redhat++.patch
git apply --stat "$PATCH"
git apply --check "$PATCH" && git apply "$PATCH"
```

검사에서 충돌하면 대상 커널의 차이를 먼저 검토한다. 이미 RedHAT++가 적용된 커널에 신규 파일을 다시 추가하는 패치가 아니다. 패치 적용 직후 원복할 때는 같은 트리에서 다음을 실행한다.

```bash
git apply --reverse --check "$PATCH" && git apply --reverse "$PATCH"
```

6.8.0 대상 파일에서 적용과 역적용을 검사했다. 실험 장비의 전체 커널 빌드와 부팅은 미검증이다. TCP 소켓 구조체가 달라지므로 대상 커널과 관련 모듈을 함께 다시 빌드한다. 부팅 후 `uname -r`와 `/sys/module/*/parameters/zero_features`를 확인한다.

## 파일 위치

| 경로 | 역할 |
|---|---|
| `include/linux/tcp.h` | TCP 소켓별 상태와 quick ACK 플래그 |
| `include/net/tcp.h`, `net/ipv4/tcp_timer.c` | Zero 타이머 정리와 초기화 |
| `include/net/netns/ipv4.h`, `net/ipv4/{tcp_ipv4.c,sysctl_net_ipv4.c}` | 네임스페이스별 설정, 기본값, sysctl 등록 |
| `include/net/tcp_redhat*.h` | 제어 상태 및 함수 선언 |
| `net/ipv4/{tcp_input.c,tcp_output.c}` | 수신 처리, quick ACK, 윈도 결정 및 광고 |
| `net/ipv4/{Makefile,tcp_redhat.c}` | 빌드 등록과 제어기 진입점 |
| `net/ipv4/tcp_redhat_{feedback,zero}_{core,impl}.h` | 각 경로의 계산 및 커널 연동 |

이 폴더 바로 아래의 `tcp_redhat_zero*.h` 3개는 기존 `../tests/zero_trial.sh`용 상대 심볼릭 링크다. 커널 소스에 설치할 파일은 위 표의 실제 경로를 따른다. 모의 시험은 이 폴더에서 `bash ../tests/zero_trial.sh`로 실행한다. H와 I를 비교할 때는 `feedback_mode=0`, `zero_rwnd_enable=Y`, `zero_reopen_ms=100`, 동적 recovery 활성화를 공통으로 두고 `zero_features`를 각각 0과 15로 설정한다.
