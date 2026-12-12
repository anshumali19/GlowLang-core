# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.16.2"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.2/glowlang-macos-arm64.tar.gz"
      sha256 "5861d90bc1a8f4511965047de732bdc11c17a50e37ae28a7c0362cca5675487e"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.2/glowlang-macos-x64.tar.gz"
      sha256 "e49baff2601d505d52f7fd2a9efa177a7c97376fae0fc9b3ffef6509ea504209"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.2/glowlang-linux-x64.tar.gz"
    sha256 "d601568b35443fad3dc0c735d235a2faa19f5f518f317344ef53fcdfa963ea54"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    # glowlang build --c links with these, looked up next to glowlang. Only
    # the Linux archive has them; build --c has not been tried on macOS.
    libexec.install "libglowlang.a", "glowlang_embed.h" if OS.linux?
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
