pkgname=sinwm
pkgver=2.0.0
pkgrel=1
pkgdesc="Sin Window Manager"
arch=('x86_64')
url="https://github.com/porsager/sinwm"
depends=('libxcb' 'libpng')
makedepends=('pkgconf')
source=("sinwm.c" "Makefile")
sha256sums=('SKIP' 'SKIP')

build() {
  make
}

package() {
  make PREFIX=/usr DESTDIR="$pkgdir" install
}
