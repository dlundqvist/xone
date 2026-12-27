{
  description = "Ubuntu VM test for xone DKMS install and module loading";

  inputs = {
    nixpkgs.url = "github:nixos/nixpkgs?ref=nixos-unstable";
    nix-vm-test = {
      url = "github:numtide/nix-vm-test";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };

  outputs =
    {
      self,
      nixpkgs,
      nix-vm-test,
    }:
    let
      vmTest = nix-vm-test.lib.x86_64-linux.ubuntu."24_04" {
        diskSize = "+4G";
        memorySize = 2048;
        cpus = 4;
        sharedDirs.xone = {
          source = "${./.}";
          target = "/mnt/xone";
        };
        testScript = ''
          vm.wait_for_unit("multi-user.target")
          vm.succeed("/mnt/xone/tests/vm-test.sh /mnt/xone")
        '';
      };
    in
    {
      packages.x86_64-linux = {
        vm-test = vmTest.driver;
        vm-test-interactive = vmTest.driverInteractive;
        default = vmTest.driver;
      };
    };
}
