# Maintainer: Saeed Badreldin <saeed@helwanlinux.org>
pkgname=hel-compress
pkgver=2.0.0
pkgrel=1
pkgdesc="Fast, safe archiver: parallel zstd/xz/deflate/bzip2, Argon2id + XChaCha20-Poly1305 encryption, GTK3 GUI, reads zip/tar/7z/rar"
arch=('x86_64' 'aarch64')
url="https://github.com/helwan-linux/hel-compress"
license=('MIT')
depends=('zlib' 'bzip2' 'zstd' 'xz' 'libsodium' 'libarchive' 'gtk3')
optdepends=('libnotify: desktop notifications from the file-manager actions'
            'nemo: right-click actions on Cinnamon')
makedepends=('gcc' 'make' 'pkgconf')
checkdepends=('zip' 'diffutils' 'tar')
source=("git+https://github.com/helwan-linux/hel-compress.git")
sha256sums=('SKIP')

build() {
    cd "$pkgname/$pkgname"
    make
}

check() {
    cd "$pkgname/$pkgname"
    make test
}

package() {
    cd "$pkgname/$pkgname"
    make DESTDIR="$pkgdir" PREFIX=/usr install
    install -Dm644 ../LICENSE "$pkgdir/usr/share/licenses/$pkgname/LICENSE"
}
