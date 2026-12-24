# Build and install: makepkg -si
pkgname=pipewire-declick
pkgver=1.0.1rc1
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
sha256sums=('66cbdea55fbb571cdafe57d7cc15ee71cea5ad232020596db95314f2c65cb077'
            '2b3f2c99147eae61891a5a6bb6ce0500b900103a4b72f5cad37384921df81bb0'
            '9c8b191fae560f413d28d37659297bbf920cbcdc5092288b9911cf98e7025cc8'
            '0a4e9e319035b601e94248cc098e7646bd7a0236de84803218f18c32eec47b95'
            '524cbab9b6ebe1171ab37e3fbf33b67856c130d6cd14384e47743e6f4e1a7b77'
            '009515a445977bd6afb1f4c03d4cb543e70087311c5c66639610293122eb4c02'
            'b014fa0d343654916eea58f0dc6dc8b94cd944a805ad67915457c115ff89d333')

build() {
  make -B
}

package() {
  make DESTDIR="$pkgdir" install
  install -Dm644 LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
