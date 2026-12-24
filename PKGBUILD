# Build and install: makepkg -si
pkgname=pipewire-declick
pkgver=1.1rc1
pkgrel=1
pkgdesc="Removes PipeWire clicks on pause, seek and volume change"
arch=('x86_64' 'aarch64')
url='https://github.com/unwindst/pipewire-declick'
license=('0BSD')
depends=('glibc' 'libpipewire' 'pipewire-pulse' 'wireplumber>=0.5' 'systemd' 'bash')
optdepends=('libnotify: notification when the filter turns itself off')
options=('!debug')
install=pipewire-declick.install
source=('Makefile' 'pw-declick.c' 'pw-declick-run' 'pw-declick.service' 'declick.lua' '90-pw-declick.conf' 'LICENSE')
sha256sums=('6b8a14265446f7bf32f283f1d088ffbc6c6552bcbcda81c59ab086efd63a4bbb'
            '27e16b31e47669b109a4bbf78daab5c15c24579258f25337401ff226e81883ce'
            '9c8b191fae560f413d28d37659297bbf920cbcdc5092288b9911cf98e7025cc8'
            '0a4e9e319035b601e94248cc098e7646bd7a0236de84803218f18c32eec47b95'
            '745c8b332a05145fc97452444292a5c656b8ca730d1ba942d21d7c254aa53795'
            '009515a445977bd6afb1f4c03d4cb543e70087311c5c66639610293122eb4c02'
            'b014fa0d343654916eea58f0dc6dc8b94cd944a805ad67915457c115ff89d333')

build() {
  make -B
}

package() {
  make DESTDIR="$pkgdir" install
  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
