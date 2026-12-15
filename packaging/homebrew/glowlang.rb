# Homebrew formula for GlowLang (macOS Apple silicon, macOS Intel, Linux x64).
# Install directly from a checkout:
#   brew install --formula packaging/homebrew/glowlang.rb
# Or copy into an anshumali19/homebrew-tap repository under Formula/glowlang.rb
# for `brew install anshumali19/tap/glowlang`.
class Glowlang < Formula
  desc "JIT-compiled scripting language with built-in HTTP, SQLite, PostgreSQL and gdu"
  homepage "https://github.com/anshumali19/GlowLang-core"
  version "1.16.4"
  license "Apache-2.0"

  on_macos do
    if Hardware::CPU.arm?
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.4/glowlang-macos-arm64.tar.gz"
      sha256 "cb917e2d3bef5bbf0b89456c9be2d08716187dd158924b895d2cc9bdbc278a5a"
    else
      url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.4/glowlang-macos-x64.tar.gz"
      sha256 "dfecb591cca67aa46bdd74c559e4449d769086e1be9b437779302bee73b7324b"
    end
  end

  on_linux do
    url "https://github.com/anshumali19/GlowLang-packages/releases/download/v1.16.4/glowlang-linux-x64.tar.gz"
    sha256 "1d01b3b5a438571169dc28de1157fce90744096fd28732ef0cb9e14f8b5d7950"
  end

  def install
    # Keep lib/ next to glowlang inside libexec so `use` and `glowlang new`
    # always find the standard library regardless of the working directory.
    libexec.install "glowlang", "gdu", "lib"
    # glowlang build --c links with these, looked up next to glowlang.
    libexec.install "libglowlang.a", "glowlang_embed.h"
    bin.write_exec_script libexec/"glowlang", libexec/"gdu"
  end

  test do
    (testpath/"hello.glow").write('show "brew ok"')
    assert_equal "brew ok\n", shell_output("#{bin}/glowlang run #{testpath}/hello.glow")
    assert_match "gdu", shell_output("#{bin}/gdu --version")
  end
end
